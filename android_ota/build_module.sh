#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

discover_ndk_bin() {
    local candidates=()
    if [[ -n "${NDK_BIN:-}" ]]; then
        candidates+=("$NDK_BIN")
    fi
    if [[ -d "/home/user/ndk/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin" ]]; then
        candidates+=("/home/user/ndk/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin")
    fi
    if [[ -n "${ANDROID_NDK_LATEST_HOME:-}" ]]; then
        candidates+=("${ANDROID_NDK_LATEST_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin")
    fi
    if [[ -n "${ANDROID_NDK_HOME:-}" ]]; then
        candidates+=("${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin")
    fi
    if [[ -d "/usr/local/lib/android/sdk/ndk" ]]; then
        while IFS= read -r d; do
            candidates+=("${d}/toolchains/llvm/prebuilt/linux-x86_64/bin")
        done < <(find /usr/local/lib/android/sdk/ndk -mindepth 1 -maxdepth 1 -type d | sort -rV)
    fi
    for c in "${candidates[@]}"; do
        if [[ -d "$c" ]]; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

NDK_BIN="$(discover_ndk_bin || true)"
if [[ -z "$NDK_BIN" || ! -d "$NDK_BIN" ]]; then
    echo "ERROR: Android NDK LLVM bin directory not found (checked NDK_BIN, /home/user/ndk/android-ndk-r29, ANDROID_NDK_*)" >&2
    exit 1
fi

NDK_ROOT="$(cd "$NDK_BIN/../../../../.." 2>/dev/null && pwd || true)"
ACTUAL_NDK_REVISION=""
if [[ -n "$NDK_ROOT" && -f "$NDK_ROOT/source.properties" ]]; then
    ACTUAL_NDK_REVISION="$(awk -F= '/^[[:space:]]*Pkg\.Revision[[:space:]]*=/{gsub(/^[[:space:]]+|[[:space:]]+$/, "", $2); print $2; exit}' "$NDK_ROOT/source.properties")"
fi
if [[ -n "${EXPECTED_NDK_REVISION:-}" && "$ACTUAL_NDK_REVISION" != "$EXPECTED_NDK_REVISION" ]]; then
    echo "ERROR: Android NDK revision mismatch: got '${ACTUAL_NDK_REVISION:-unknown}' (from $NDK_BIN), expected '${EXPECTED_NDK_REVISION}'" >&2
    exit 1
fi

CC=""
CXX=""
if [[ -x "${NDK_BIN}/aarch64-linux-android35-clang" && -x "${NDK_BIN}/aarch64-linux-android35-clang++" ]]; then
    CC="${NDK_BIN}/aarch64-linux-android35-clang"
    CXX="${NDK_BIN}/aarch64-linux-android35-clang++"
else
    for api in 36 35 34 33 32 31 30; do
        if [[ -x "${NDK_BIN}/aarch64-linux-android${api}-clang" && -x "${NDK_BIN}/aarch64-linux-android${api}-clang++" ]]; then
            CC="${NDK_BIN}/aarch64-linux-android${api}-clang"
            CXX="${NDK_BIN}/aarch64-linux-android${api}-clang++"
            break
        fi
    done
fi

if [[ -z "$CC" || -z "$CXX" ]]; then
    echo "ERROR: AArch64 Android NDK clang compiler (>= API 30) not found in $NDK_BIN" >&2
    exit 1
fi
echo "Using NDK compilers: $CC (revision: ${ACTUAL_NDK_REVISION:-unknown})"

BUILD_DIR="$SCRIPT_DIR/build"
STAGE_DIR="$BUILD_DIR/module_stage"
OUT_DIR="$SCRIPT_DIR/output"

IS_SHALLOW="$(git -C "$REPO_ROOT" -c safe.directory="$REPO_ROOT" rev-parse --is-shallow-repository 2>/dev/null || echo "true")"
if [[ "$IS_SHALLOW" == "true" && "${ALLOW_SHALLOW_VERSION:-0}" != "1" ]]; then
    echo "ERROR: Shallow git clone detected; fetch-depth=0 is required for commit-count versionCode." >&2
    exit 1
fi
MOD_VERSION_CODE="${MOD_VERSION_CODE:-$(git -C "$REPO_ROOT" -c safe.directory="$REPO_ROOT" rev-list --count HEAD 2>/dev/null || echo "")}"
if ! echo "$MOD_VERSION_CODE" | grep -Eq '^[1-9][0-9]*$'; then
    echo "ERROR: Invalid MOD_VERSION_CODE '$MOD_VERSION_CODE'." >&2
    exit 1
fi
if [[ ! -f "$REPO_ROOT/VERSION" ]]; then
    echo "ERROR: Missing $REPO_ROOT/VERSION" >&2
    exit 1
fi
MOD_VERSION_NAME="$(tr -d '\r\n' < "$REPO_ROOT/VERSION" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')"
if ! echo "$MOD_VERSION_NAME" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+(-(rc[0-9]+|dev|beta))?$'; then
    echo "ERROR: Invalid VERSION '$MOD_VERSION_NAME' (expected vx.y.z[-rc1|-rc2|-dev|-beta])." >&2
    exit 1
fi

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR" "$OUT_DIR"
cp -a "$SCRIPT_DIR/module_template" "$STAGE_DIR"
rm -rf "$STAGE_DIR/system"
mkdir -p "$STAGE_DIR/bin" "$STAGE_DIR/lib64" "$STAGE_DIR/webroot"
for legal_file in LICENSE THIRD_PARTY_NOTICES.md; do
    if [[ -f "$REPO_ROOT/$legal_file" ]]; then
        cp -f "$REPO_ROOT/$legal_file" "$STAGE_DIR/$legal_file"
    fi
done

sed -i "s/^version=.*/version=${MOD_VERSION_NAME}/" "$STAGE_DIR/module.prop"
sed -i "s/^versionCode=.*/versionCode=${MOD_VERSION_CODE}/" "$STAGE_DIR/module.prop"
rm -f "$STAGE_DIR/action.sh"

COMMON_CFLAGS=(-O2 -Wall -Wextra -Werror -fPIE -mbranch-protection=standard -I"$SCRIPT_DIR/src")
COMMON_LDFLAGS=(-pie)

echo "[1/5] Building pabl_ue_shim (AArch64)..."
"$CC" "${COMMON_CFLAGS[@]}" "${COMMON_LDFLAGS[@]}" \
    "$SCRIPT_DIR/src/pabl_ue_shim.c" \
    -o "$STAGE_DIR/bin/pabl_ue_shim"

echo "[2/5] Building libpabl_ue_hook.so (AArch64)..."
"$CXX" -O2 -Wall -Wextra -Werror -std=c++20 -fPIC -shared -mbranch-protection=standard \
    "$SCRIPT_DIR/src/pabl_ue_hook.cpp" \
    -lbinder_ndk -ldl -llog \
    -o "$STAGE_DIR/lib64/libpabl_ue_hook.so"

echo "[3/5] Building pabld (AArch64)..."
"$CC" "${COMMON_CFLAGS[@]}" "${COMMON_LDFLAGS[@]}" -pthread \
    "$SCRIPT_DIR/src/pabld.c" \
    "$SCRIPT_DIR/src/plugin_mgr.c" \
    "$SCRIPT_DIR/src/plugin_zip.c" \
    "$SCRIPT_DIR/src/event_bus.c" \
    "$SCRIPT_DIR/src/http_fetch.c" \
    "$SCRIPT_DIR/src/trailing_boot_host.c" \
    "$SCRIPT_DIR/src/misc_hint.c" \
    "$SCRIPT_DIR/src/crypto_util.c" \
    "$SCRIPT_DIR/src/lun4_gpt.c" \
    -ldl -lz \
    -o "$STAGE_DIR/bin/pabld"

echo "[4/5] Building and running host test binaries..."
clang -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR/src" \
    "$SCRIPT_DIR/src/test_lossless_roundtrip.c" \
    "$SCRIPT_DIR/src/trailing_boot_host.c" \
    "$SCRIPT_DIR/src/crypto_util.c" \
    -lz \
    -o "$BUILD_DIR/test_lossless_roundtrip"
clang -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR/src" \
    "$SCRIPT_DIR/src/test_misc_hint.c" \
    "$SCRIPT_DIR/src/misc_hint.c" \
    "$SCRIPT_DIR/src/crypto_util.c" \
    -o "$BUILD_DIR/test_misc_hint"
clang -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR/src" \
    "$SCRIPT_DIR/src/test_flash_pabl.c" \
    "$SCRIPT_DIR/src/trailing_boot_host.c" \
    "$SCRIPT_DIR/src/crypto_util.c" \
    -lz \
    -o "$BUILD_DIR/test_flash_pabl"
clang -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR/src" \
    "$SCRIPT_DIR/src/test_lun4_gpt.c" \
    "$SCRIPT_DIR/src/lun4_gpt.c" \
    -o "$BUILD_DIR/test_lun4_gpt"
clang -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR/src" \
    "$SCRIPT_DIR/src/pabld.c" \
    "$SCRIPT_DIR/src/plugin_mgr.c" \
    "$SCRIPT_DIR/src/plugin_zip.c" \
    "$SCRIPT_DIR/src/event_bus.c" \
    "$SCRIPT_DIR/src/http_fetch.c" \
    "$SCRIPT_DIR/src/trailing_boot_host.c" \
    "$SCRIPT_DIR/src/misc_hint.c" \
    "$SCRIPT_DIR/src/crypto_util.c" \
    "$SCRIPT_DIR/src/lun4_gpt.c" \
    -pthread -ldl -lz \
    -o "$BUILD_DIR/pabld_host"
"$BUILD_DIR/test_misc_hint"
"$BUILD_DIR/test_flash_pabl"
"$BUILD_DIR/test_lun4_gpt"
python3 - "$BUILD_DIR/pabld_host" "$STAGE_DIR/webroot" "$STAGE_DIR" "$SCRIPT_DIR" <<'PY'
import base64
import glob
import hashlib
import http.server
import json
import os
import re
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

pabld_host, webroot, stage_dir, script_dir = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]

with tempfile.TemporaryDirectory() as td:
    cfg = os.path.join(td, "config.conf")
    missing_cfg = os.path.join(td, "nonexistent.conf")

    r = subprocess.run([pabld_host, "config-get", "--json", "--config-file", missing_cfg],
                       capture_output=True, text=True, check=True)
    d = json.loads(r.stdout)
    assert d["config_exists"] is False
    assert d["pinned_partitions"] == ["abl", "xbl"], d
    assert d["ksud_restore_init_boot"] is True, d
    assert d["ksud_patch_ota"] is True, d
    assert d["ksud_kmi"] == "auto", d
    assert d["manifest_url"] == "https://raw.githubusercontent.com/WASDDestroy/post-abl-fastboot/main/update.json", d
    assert "recovery_exists" in d and "recovery_pinned_present" in d and "recovery_stock_present" in d, d

    with open(cfg, "w", encoding="utf-8") as f:
        f.write("# user comment\n")
        f.write("device_id=mojito\n")
        f.write("gpt_holes=tb522\n")
        f.write("pinned_partitions=abl,xbl\n")
        f.write("pinned_partitions=stale_dup\n")

    subprocess.run([
        pabld_host, "config-set", "--config-file", cfg,
        "--pinned-partitions", "abl,xbl,recovery",
        "--ksud-restore-init-boot", "0",
        "--ksud-patch-ota", "0",
        "--ksud-kmi", "android15-6.6",
    ], check=True, capture_output=True, text=True)

    with open(cfg, "r", encoding="utf-8") as f:
        cfg_txt = f.read()
    assert "# user comment" in cfg_txt
    assert "device_id=mojito" in cfg_txt
    assert "gpt_holes=tb522" in cfg_txt
    assert "stale_dup" not in cfg_txt

    r = subprocess.run([pabld_host, "config-get", "--json", "--config-file", cfg],
                       capture_output=True, text=True, check=True)
    d = json.loads(r.stdout)
    assert d["config_exists"] is True
    assert d["pinned_partitions"] == ["abl", "xbl", "recovery"], d
    assert d["ksud_restore_init_boot"] is False, d
    assert d["ksud_patch_ota"] is False, d
    assert d["ksud_kmi"] == "android15-6.6", d

    subprocess.run([
        pabld_host, "config-set", "--config-file", cfg,
        "--pinned-partitions", "none",
        "--ksud-restore-init-boot", "1",
        "--ksud-patch-ota", "1",
        "--ksud-kmi", "auto",
    ], check=True, capture_output=True, text=True)
    r = subprocess.run([pabld_host, "config-get", "--json", "--config-file", cfg],
                       capture_output=True, text=True, check=True)
    d = json.loads(r.stdout)
    assert d["pinned_partitions"] == [], d
    assert d["ksud_restore_init_boot"] is True, d
    assert d["ksud_patch_ota"] is True, d
    assert d["ksud_kmi"] == "auto", d

    bad_cases = [
        ["--pinned-partitions", "boot"],
        ["--pinned-partitions", "init_boot"],
        ["--pinned-partitions", "recovery_a"],
        ["--pinned-partitions", "abl,abl"],
        ["--pinned-partitions", "../bad"],
        ["--pinned-partitions", "abl,,xbl"],
        ["--ksud-restore-init-boot", "2"],
        ["--ksud-patch-ota", "yes"],
        ["--ksud-kmi", "badkmi"],
    ]
    for args in bad_cases:
        bad = subprocess.run([pabld_host, "config-set", "--config-file", cfg] + args,
                             capture_output=True, text=True)
        assert bad.returncode != 0, f"Expected failure for {args}"

    # Verify stage-b64 --target import (>8 MiB exceeds PABL-FB 0x7FF000 cap) & init-baseline import
    work_dir = os.path.join(td, "work")
    stock_dir = os.path.join(td, "stock")
    pinned_dir = os.path.join(td, "pinned")
    ib_payload = b"ANDROID!" + (b"\x5A" * (8 * 1024 * 1024 + 4088))  # 8 MiB + 4 KiB
    ib_sha = hashlib.sha256(ib_payload).hexdigest()
    chunk_sz = 49152  # 48 KiB -> 64 KiB base64 (< 128 KiB Linux MAX_ARG_STRLEN)
    for idx in range(0, len(ib_payload), chunk_sz):
        flag = "--begin" if idx == 0 else "--append"
        b64 = base64.b64encode(ib_payload[idx:idx + chunk_sz]).decode("ascii")
        subprocess.run([
            pabld_host, "stage-b64", "--target", "import", "--work-dir", work_dir, flag, b64
        ], check=True, capture_output=True, text=True)
    cr = subprocess.run([
        pabld_host, "stage-b64", "--target", "import", "--work-dir", work_dir, "--commit"
    ], check=True, capture_output=True, text=True)
    assert ib_sha in cr.stdout, cr.stdout

    staged_ib = os.path.join(work_dir, "import_stage.img")
    twrp_img = os.path.join(td, "twrp.img")
    twrp_payload = b"ANDROID!" + (b"\x3C" * (64 * 1024 - 8))
    with open(twrp_img, "wb") as f:
        f.write(twrp_payload)

    subprocess.run([
        pabld_host, "init-baseline", "--slot", "a",
        "--stock-dir", stock_dir, "--pinned-dir", pinned_dir,
        "--no-reload", "--no-capture",
        "--stock-init-boot", staged_ib,
        "--pinned-recovery", twrp_img,
    ], check=True, capture_output=True, text=True)

    out_ib = os.path.join(stock_dir, "slot_a", "init_boot.img")
    out_rec = os.path.join(pinned_dir, "recovery.img")
    assert os.path.isfile(out_ib) and os.path.isfile(out_ib + ".sha256")
    assert os.path.isfile(out_rec) and os.path.isfile(out_rec + ".sha256")
    assert open(out_ib + ".sha256", encoding="utf-8").read().strip() == ib_sha
    assert open(out_rec + ".sha256", encoding="utf-8").read().strip() == hashlib.sha256(twrp_payload).hexdigest()

    subprocess.run([
        pabld_host, "stage-b64", "--target", "import", "--work-dir", work_dir, "--abort"
    ], check=True, capture_output=True, text=True)
    assert not os.path.exists(staged_ib)

    bad_img = os.path.join(td, "garbage.img")
    with open(bad_img, "wb") as f:
        f.write(b"NOT_ANDROID" * 512)
    for bad_flag in ("--stock-init-boot", "--pinned-recovery", "--stock-recovery"):
        bad_imp = subprocess.run([
            pabld_host, "init-baseline", "--slot", "a",
            "--stock-dir", stock_dir, "--pinned-dir", pinned_dir,
            "--no-reload", "--no-capture", bad_flag, bad_img,
        ], capture_output=True, text=True)
        assert bad_imp.returncode != 0, f"Expected failure for invalid magic on {bad_flag}"
    bad_blk = subprocess.run([
        pabld_host, "init-baseline", "--slot", "a",
        "--stock-dir", stock_dir, "--pinned-dir", pinned_dir,
        "--no-reload", "--no-capture", "--stock-init-boot", "/dev/block/fake_init_boot",
    ], capture_output=True, text=True)
    assert bad_blk.returncode != 0, "Expected /dev/block/ rejection for --stock-init-boot"

    # Verify webui-init combined JSON payload
    misc_file = os.path.join(td, "misc.img")
    with open(misc_file, "wb") as f:
        f.write(b"\x00" * 65536)
    wi = subprocess.run([
        pabld_host, "webui-init", "--json", "--config-file", cfg, "--misc-file", misc_file
    ], check=True, capture_output=True, text=True)
    wi_json = json.loads(wi.stdout)
    assert "state" in wi_json and "config" in wi_json, wi_json
    assert "active_slot" in wi_json["state"] and "valid" in wi_json["state"], wi_json["state"]
    assert wi_json["config"]["pinned_partitions"] == [], wi_json["config"]
    assert wi_json["config"]["ksud_kmi"] == "auto", wi_json["config"]

    # Verify list-dir (single-dir scan, .img filter, hidden filter, sort order, --all, error cases)
    ld_root = os.path.join(td, "list_dir_test")
    os.makedirs(os.path.join(ld_root, "sub"), exist_ok=True)
    os.makedirs(os.path.join(ld_root, ".hidden_dir"), exist_ok=True)
    older_img = os.path.join(ld_root, "older.img")
    newer_img = os.path.join(ld_root, "newer.img")
    hidden_img = os.path.join(ld_root, ".secret.img")
    song_mp3 = os.path.join(ld_root, "song.mp3")
    photo_jpg = os.path.join(ld_root, "photo.jpg")
    for p, content in (
        (older_img, b"OLD" * 100),
        (newer_img, b"NEW" * 200),
        (hidden_img, b"HID" * 50),
        (song_mp3, b"MP3" * 300),
        (photo_jpg, b"JPG" * 400),
    ):
        with open(p, "wb") as f:
            f.write(content)
    os.utime(older_img, (1700000100, 1700000100))
    os.utime(newer_img, (1700000200, 1700000200))

    ld1 = subprocess.run([pabld_host, "list-dir", "--json", ld_root],
                         check=True, capture_output=True, text=True)
    lj1 = json.loads(ld1.stdout)
    assert [(e["name"], e["type"]) for e in lj1["entries"]] == [
        ("sub", "dir"), ("newer.img", "file"), ("older.img", "file")
    ], lj1
    assert lj1["skipped"] == 4, lj1
    assert lj1["truncated"] is False, lj1
    assert lj1["parent"] == os.path.dirname(os.path.realpath(ld_root)), lj1

    ld2 = subprocess.run([pabld_host, "list-dir", "--json", "--all", ld_root],
                         check=True, capture_output=True, text=True)
    lj2 = json.loads(ld2.stdout)
    names2 = {e["name"] for e in lj2["entries"]}
    assert {"sub", ".hidden_dir", "newer.img", "older.img", ".secret.img", "song.mp3", "photo.jpg"} == names2, lj2
    assert lj2["skipped"] == 0, lj2

    for bad_dir in (os.path.join(td, "does_not_exist"), song_mp3):
        bad_ld = subprocess.run([pabld_host, "list-dir", "--json", bad_dir],
                                capture_output=True, text=True)
        assert bad_ld.returncode != 0, f"Expected failure for list-dir {bad_dir}"

    # Verify stage-b64 --begin-stdin / --append-stdin roundtrip
    stdin_work = os.path.join(td, "work_stdin")
    stdin_payload = bytes((i * 53 + 7) & 0xFF for i in range(300000))
    stdin_sha = hashlib.sha256(stdin_payload).hexdigest()
    half = 196608
    for idx, chunk in enumerate((stdin_payload[:half], stdin_payload[half:])):
        flag = "--begin-stdin" if idx == 0 else "--append-stdin"
        b64_txt = base64.b64encode(chunk).decode("ascii") + "\n"
        subprocess.run([
            pabld_host, "stage-b64", "--target", "import", "--work-dir", stdin_work, flag
        ], input=b64_txt, check=True, capture_output=True, text=True)
    sr = subprocess.run([
        pabld_host, "stage-b64", "--target", "import", "--work-dir", stdin_work, "--commit"
    ], check=True, capture_output=True, text=True)
    assert stdin_sha in sr.stdout, sr.stdout
    subprocess.run([
        pabld_host, "stage-b64", "--target", "import", "--work-dir", stdin_work, "--abort"
    ], check=True, capture_output=True, text=True)

    # Verify fetch-url against local HTTP & HTTPS servers (both curl and --no-curl native engine)
    fetch_payload = bytes((i * 37 + 13) & 0xFF for i in range(70000))
    fetch_sha = hashlib.sha256(fetch_payload).hexdigest()
    bad_sha = "0" * 64

    class FetchHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/data.bin":
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(fetch_payload)))
                self.end_headers()
                self.wfile.write(fetch_payload)
            elif self.path == "/chunked.bin":
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                for off in range(0, len(fetch_payload), 10000):
                    part = fetch_payload[off:off + 10000]
                    self.wfile.write(f"{len(part):x}\r\n".encode("ascii"))
                    self.wfile.write(part + b"\r\n")
                self.wfile.write(b"0\r\n\r\n")
            elif self.path == "/redir-abs":
                port = self.server.server_address[1]
                scheme = "https" if getattr(self.server, "is_tls", False) else "http"
                self.send_response(302)
                self.send_header("Location", f"{scheme}://127.0.0.1:{port}/data.bin")
                self.end_headers()
            elif self.path == "/sub/redir-rel":
                self.send_response(301)
                self.send_header("Location", "../data.bin")
                self.end_headers()
            elif self.path == "/404":
                self.send_response(404)
                self.send_header("Content-Length", "9")
                self.end_headers()
                self.wfile.write(b"not found")
            else:
                self.send_response(404)
                self.end_headers()

    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), FetchHandler)
    hport = httpd.server_address[1]
    ht = threading.Thread(target=httpd.serve_forever, daemon=True)
    ht.start()
    try:
        base_url = f"http://127.0.0.1:{hport}"
        no_proxy_env = os.environ.copy()
        no_proxy_env["no_proxy"] = "127.0.0.1,localhost"
        no_proxy_env["NO_PROXY"] = "127.0.0.1,localhost"

        for label, extra in (("curl", []), ("native", ["--no-curl"])):
            out_f = os.path.join(td, f"fetched_{label}.bin")
            r = subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/data.bin",
                "--out", out_f, "--sha256", fetch_sha,
                "--min-size", "1000", "--max-size", "100000", "--json",
            ] + extra, check=True, capture_output=True, text=True, env=no_proxy_env)
            meta = json.loads(r.stdout)
            assert meta["size"] == len(fetch_payload), (label, meta)
            assert meta["sha256"] == fetch_sha, (label, meta)
            assert meta["engine"] == label, (label, meta)
            assert open(out_f, "rb").read() == fetch_payload, label

            # --stdout mode
            rs = subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/data.bin", "--stdout",
            ] + extra, check=True, capture_output=True, env=no_proxy_env)
            assert rs.stdout == fetch_payload, label

            # 302 absolute redirect
            rr1 = os.path.join(td, f"redir_abs_{label}.bin")
            subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/redir-abs",
                "--out", rr1, "--sha256", fetch_sha,
            ] + extra, check=True, capture_output=True, text=True, env=no_proxy_env)
            assert open(rr1, "rb").read() == fetch_payload, label

            # 301 relative redirect
            rr2 = os.path.join(td, f"redir_rel_{label}.bin")
            subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/sub/redir-rel",
                "--out", rr2, "--sha256", fetch_sha,
            ] + extra, check=True, capture_output=True, text=True, env=no_proxy_env)
            assert open(rr2, "rb").read() == fetch_payload, label

            # Transfer-Encoding: chunked
            rc = os.path.join(td, f"chunked_{label}.bin")
            subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/chunked.bin",
                "--out", rc, "--sha256", fetch_sha,
            ] + extra, check=True, capture_output=True, text=True, env=no_proxy_env)
            assert open(rc, "rb").read() == fetch_payload, label

            # SHA mismatch must fail and leave no output or .tmp.* file
            bad_out = os.path.join(td, f"bad_sha_{label}.bin")
            rb = subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/data.bin",
                "--out", bad_out, "--sha256", bad_sha,
            ] + extra, capture_output=True, text=True, env=no_proxy_env)
            assert rb.returncode != 0, f"Expected SHA mismatch failure for {label}"
            assert not os.path.exists(bad_out) and not glob.glob(bad_out + ".tmp.*")

            # --max-size enforcement
            max_out = os.path.join(td, f"max_{label}.bin")
            rmx = subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/data.bin",
                "--out", max_out, "--max-size", "1024",
            ] + extra, capture_output=True, text=True, env=no_proxy_env)
            assert rmx.returncode != 0, f"Expected max-size failure for {label}"
            assert not os.path.exists(max_out) and not glob.glob(max_out + ".tmp.*")

            # --min-size enforcement
            min_out = os.path.join(td, f"min_{label}.bin")
            rmn = subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/data.bin",
                "--out", min_out, "--min-size", "999999",
            ] + extra, capture_output=True, text=True, env=no_proxy_env)
            assert rmn.returncode != 0, f"Expected min-size failure for {label}"
            assert not os.path.exists(min_out) and not glob.glob(min_out + ".tmp.*")

            # HTTP 404
            e404 = subprocess.run([
                pabld_host, "fetch-url", f"{base_url}/404", "--stdout",
            ] + extra, capture_output=True, text=True, env=no_proxy_env)
            assert e404.returncode != 0, f"Expected 404 failure for {label}"

            # Reject file:// URL
            efile = subprocess.run([
                pabld_host, "fetch-url", "file:///etc/passwd", "--stdout",
            ] + extra, capture_output=True, text=True, env=no_proxy_env)
            assert efile.returncode != 0, f"Expected file:// rejection for {label}"
    finally:
        httpd.shutdown()
        httpd.server_close()

    # Local HTTPS test with self-signed cert (SAN IP:127.0.0.1) for native TLS engine
    cert_path = os.path.join(td, "test_cert.pem")
    key_path = os.path.join(td, "test_key.pem")
    subprocess.run([
        "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", key_path, "-out", cert_path, "-days", "1",
        "-subj", "/CN=127.0.0.1",
        "-addext", "subjectAltName=IP:127.0.0.1",
    ], check=True, capture_output=True, text=True)

    ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ssl_ctx.load_cert_chain(certfile=cert_path, keyfile=key_path)
    httpsd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), FetchHandler)
    httpsd.is_tls = True
    httpsd.socket = ssl_ctx.wrap_socket(httpsd.socket, server_side=True)
    sport = httpsd.server_address[1]
    st = threading.Thread(target=httpsd.serve_forever, daemon=True)
    st.start()
    try:
        surl = f"https://127.0.0.1:{sport}/data.bin"
        no_proxy_env = os.environ.copy()
        no_proxy_env["no_proxy"] = "127.0.0.1,localhost"
        no_proxy_env["NO_PROXY"] = "127.0.0.1,localhost"

        tls_out = os.path.join(td, "tls_ok.bin")
        rt_ok = subprocess.run([
            pabld_host, "fetch-url", surl,
            "--out", tls_out, "--sha256", fetch_sha,
            "--no-curl", "--ca-file", cert_path, "--json",
        ], check=True, capture_output=True, text=True, env=no_proxy_env)
        tm = json.loads(rt_ok.stdout)
        assert tm["engine"] == "native" and tm["sha256"] == fetch_sha, tm
        assert open(tls_out, "rb").read() == fetch_payload

        tls_untrusted = os.path.join(td, "tls_bad.bin")
        rt_bad = subprocess.run([
            pabld_host, "fetch-url", surl,
            "--out", tls_untrusted, "--no-curl",
        ], capture_output=True, text=True, env=no_proxy_env)
        assert rt_bad.returncode != 0, "Expected untrusted self-signed cert to be rejected"
        assert not os.path.exists(tls_untrusted)
    finally:
        httpsd.shutdown()
        httpsd.server_close()

    # Verify ota-check, stop-daemon, wait-ready and hot-install metadata/scripts
    def run_mock_unix_server(sock_path, responder):
        if os.path.exists(sock_path):
            os.unlink(sock_path)
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(sock_path)
        srv.listen(8)
        srv.settimeout(0.1)
        stop_ev = threading.Event()

        def serve():
            while not stop_ev.is_set():
                try:
                    conn, _ = srv.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                with conn:
                    try:
                        data = conn.recv(256).decode("utf-8", "replace").strip()
                        reply = responder(data)
                        if reply:
                            conn.sendall(reply.encode("utf-8"))
                    except OSError:
                        pass

        th = threading.Thread(target=serve, daemon=True)
        th.start()
        return stop_ev, th, srv

    bid_file = os.path.join(td, "boot_id")
    cmp_file = os.path.join(td, "completed_boot_id")
    fake_proc = os.path.join(td, "fake_proc")
    ue_pid = 4321
    os.makedirs(os.path.join(fake_proc, str(ue_pid), "fd"), exist_ok=True)
    os.makedirs(os.path.join(fake_proc, str(ue_pid), "task", "100"), exist_ok=True)
    with open(bid_file, "w", encoding="utf-8") as f:
        f.write("11111111-2222-3333-4444-555555555555\n")
    with open(cmp_file, "w", encoding="utf-8") as f:
        f.write("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\n")

    ota_sock = os.path.join(td, "ota.sock")
    ota_reply = {"val": "OK idle\n"}
    ev, th, srv = run_mock_unix_server(ota_sock, lambda req: ota_reply["val"] if req == "OTA_BUSY" else "ERR unknown\n")
    try:
        r_idle = subprocess.run([
            pabld_host, "ota-check", "--sock", ota_sock,
            "--ue-pid", str(ue_pid), "--proc-root", fake_proc,
            "--boot-id-file", bid_file, "--completed-boot-id-file", cmp_file,
        ], capture_output=True, text=True)
        assert r_idle.returncode == 0 and "OK idle" in r_idle.stdout, (r_idle.returncode, r_idle.stdout, r_idle.stderr)

        ota_reply["val"] = "BUSY migrate_in_progress\n"
        r_mig = subprocess.run([
            pabld_host, "ota-check", "--sock", ota_sock,
            "--ue-pid", str(ue_pid), "--proc-root", fake_proc,
            "--boot-id-file", bid_file, "--completed-boot-id-file", cmp_file,
        ], capture_output=True, text=True)
        assert r_mig.returncode == 2 and "migrate_in_progress" in r_mig.stdout, (r_mig.returncode, r_mig.stdout)

        ota_reply["val"] = "BUSY dirty_gpt_hole:vbmeta_a\n"
        r_hole = subprocess.run([
            pabld_host, "ota-check", "--sock", ota_sock,
            "--ue-pid", str(ue_pid), "--proc-root", fake_proc,
            "--boot-id-file", bid_file, "--completed-boot-id-file", cmp_file,
        ], capture_output=True, text=True)
        assert r_hole.returncode == 2 and "dirty_gpt_hole:vbmeta_a" in r_hole.stdout, (r_hole.returncode, r_hole.stdout)

        # Legacy daemon without OTA_BUSY returns ERR unknown command -> fall through to local checks (idle)
        ota_reply["val"] = "ERR unknown command\n"
        r_leg = subprocess.run([
            pabld_host, "ota-check", "--sock", ota_sock,
            "--ue-pid", str(ue_pid), "--proc-root", fake_proc,
            "--boot-id-file", bid_file, "--completed-boot-id-file", cmp_file,
        ], capture_output=True, text=True)
        assert r_leg.returncode == 0 and "OK idle" in r_leg.stdout, (r_leg.returncode, r_leg.stdout)
    finally:
        ev.set()
        srv.close()
        th.join(timeout=2)

    # Completed-this-boot (--no-daemon)
    with open(cmp_file, "w", encoding="utf-8") as f:
        f.write("11111111-2222-3333-4444-555555555555\n")
    r_done = subprocess.run([
        pabld_host, "ota-check", "--no-daemon",
        "--ue-pid", str(ue_pid), "--proc-root", fake_proc,
        "--boot-id-file", bid_file, "--completed-boot-id-file", cmp_file,
    ], capture_output=True, text=True)
    assert r_done.returncode == 2 and "ota_completed_pending_reboot" in r_done.stdout, (r_done.returncode, r_done.stdout)

    # Restore mismatched boot_id, test open block FD
    with open(cmp_file, "w", encoding="utf-8") as f:
        f.write("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\n")
    fd5 = os.path.join(fake_proc, str(ue_pid), "fd", "5")
    os.symlink("/dev/block/loop9", fd5)
    r_fd = subprocess.run([
        pabld_host, "ota-check", "--no-daemon",
        "--ue-pid", str(ue_pid), "--proc-root", fake_proc,
        "--boot-id-file", bid_file, "--completed-boot-id-file", cmp_file,
    ], capture_output=True, text=True)
    assert r_fd.returncode == 2 and "ue_open_block_fd:/dev/block/loop9" in r_fd.stdout, (r_fd.returncode, r_fd.stdout)
    os.unlink(fd5)

    # Test active child process
    children_f = os.path.join(fake_proc, str(ue_pid), "task", "100", "children")
    with open(children_f, "w", encoding="utf-8") as f:
        f.write("201 \n")
    r_ch = subprocess.run([
        pabld_host, "ota-check", "--no-daemon",
        "--ue-pid", str(ue_pid), "--proc-root", fake_proc,
        "--boot-id-file", bid_file, "--completed-boot-id-file", cmp_file,
    ], capture_output=True, text=True)
    assert r_ch.returncode == 2 and "ue_active_child" in r_ch.stdout, (r_ch.returncode, r_ch.stdout)
    os.unlink(children_f)

    # Test wait-ready (ready and timeout when hook missing)
    wr_sock = os.path.join(td, "wr.sock")
    wr_reply = {"val": "OK hooked=1 pid=4321 global_mount=0 holes_ready=1 loops=5 lun4=/dev/block/sde\n"}
    ev, th, srv = run_mock_unix_server(wr_sock, lambda req: wr_reply["val"] if req == "UE_STATUS" else "ERR\n")
    try:
        r_wr_ok = subprocess.run([
            pabld_host, "wait-ready", "--sock", wr_sock, "--require-hook", "--timeout-ms", "2000",
        ], capture_output=True, text=True)
        assert r_wr_ok.returncode == 0 and "hooked=1" in r_wr_ok.stdout, (r_wr_ok.returncode, r_wr_ok.stdout, r_wr_ok.stderr)

        wr_reply["val"] = "OK hooked=0 pid=-1 global_mount=0 holes_ready=1 loops=5 lun4=/dev/block/sde\n"
        r_wr_to = subprocess.run([
            pabld_host, "wait-ready", "--sock", wr_sock, "--require-hook", "--timeout-ms", "300",
        ], capture_output=True, text=True)
        assert r_wr_to.returncode == 1, (r_wr_to.returncode, r_wr_to.stdout, r_wr_to.stderr)
    finally:
        ev.set()
        srv.close()
        th.join(timeout=2)

    # Test stop-daemon (already stopped + active mock child daemon exiting on SHUTDOWN)
    sd_sock = os.path.join(td, "sd.sock")
    sd_pid_file = os.path.join(td, "sd.pid")
    r_sd0 = subprocess.run([
        pabld_host, "stop-daemon", "--sock", sd_sock, "--pid-file", sd_pid_file,
    ], capture_output=True, text=True)
    assert r_sd0.returncode == 0 and "already_stopped" in r_sd0.stdout, (r_sd0.returncode, r_sd0.stdout, r_sd0.stderr)

    mock_daemon_code = (
        "import os, socket, sys\n"
        "sock_p, pid_p = sys.argv[1], sys.argv[2]\n"
        "if os.path.exists(sock_p): os.unlink(sock_p)\n"
        "s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
        "s.bind(sock_p); s.listen(2)\n"
        "with open(pid_p, 'w') as f: f.write(f'{os.getpid()}\\n')\n"
        "c, _ = s.accept()\n"
        "req = c.recv(64).decode().strip()\n"
        "if req == 'SHUTDOWN': c.sendall(b'OK shutting_down\\n')\n"
        "c.close(); s.close()\n"
    )
    proc = subprocess.Popen([sys.executable, "-c", mock_daemon_code, sd_sock, sd_pid_file])
    for _ in range(50):
        if os.path.exists(sd_sock) and os.path.exists(sd_pid_file):
            break
        time.sleep(0.02)
    assert os.path.exists(sd_sock) and os.path.exists(sd_pid_file), "mock daemon did not start"
    r_sd1 = subprocess.run([
        pabld_host, "stop-daemon", "--sock", sd_sock, "--pid-file", sd_pid_file, "--timeout-ms", "3000",
    ], capture_output=True, text=True)
    assert r_sd1.returncode == 0 and f"pid={proc.pid}" in r_sd1.stdout, (r_sd1.returncode, r_sd1.stdout, r_sd1.stderr)
    proc.wait(timeout=3)
    assert not os.path.exists(sd_sock) and not os.path.exists(sd_pid_file)

# Verify module.prop archVer & shell syntax for all module scripts
mod_prop = open(os.path.join(stage_dir, "module.prop"), encoding="utf-8").read()
assert re.search(r"^archVer=[1-9][0-9]*$", mod_prop, re.M), f"Missing or invalid archVer in module.prop:\n{mod_prop}"
assert re.search(r"^updateJson=https://raw\.githubusercontent\.com/WASDDestroy/post-abl-fastboot/main/update\.json$", mod_prop, re.M), f"Unexpected updateJson in module.prop:\n{mod_prop}"
for sh_name in ("customize.sh", "hotinstall.sh", "post-fs-data.sh", "service.sh", "uninstall.sh"):
    sh_path = os.path.join(stage_dir, sh_name)
    assert os.path.isfile(sh_path), f"Missing module script: {sh_name}"
    subprocess.run(["sh", "-n", sh_path], check=True)
for extra_sh in (
    os.path.join(stage_dir, "plugins", "ksud_init_boot", "hook.sh"),
    os.path.join(script_dir, "examples", "dtbo_battery_unlock", "hook.sh"),
    os.path.join(script_dir, "examples", "dtbo_battery_unlock", "customize.sh"),
):
    assert os.path.isfile(extra_sh), f"Missing plugin script: {extra_sh}"
    subprocess.run(["sh", "-n", extra_sh], check=True)

# Plugin framework end-to-end host tests (discovery, overrides, security, ctl_fd, shadows, ksud_init_boot, dtbo)
with tempfile.TemporaryDirectory() as ptd:
    mod_d = os.path.join(ptd, "mod")
    data_d = os.path.join(ptd, "data")
    run_d = os.path.join(ptd, "run")
    os.makedirs(os.path.join(mod_d, "plugins"), exist_ok=True)
    os.makedirs(os.path.join(data_d, "plugins"), exist_ok=True)
    os.makedirs(os.path.join(data_d, "stock", "slot_a"), exist_ok=True)
    os.makedirs(os.path.join(data_d, "stock", "slot_b"), exist_ok=True)
    os.makedirs(os.path.join(data_d, "work"), exist_ok=True)
    os.makedirs(os.path.join(data_d, "logs"), exist_ok=True)
    os.makedirs(run_d, exist_ok=True)
    os.chmod(mod_d, 0o755)
    os.chmod(data_d, 0o700)
    os.chmod(run_d, 0o700)

    # Copy built-in ksud_init_boot into temp mod_dir
    shutil.copytree(
        os.path.join(stage_dir, "plugins", "ksud_init_boot"),
        os.path.join(mod_d, "plugins", "ksud_init_boot"),
    )
    os.chmod(os.path.join(mod_d, "plugins", "ksud_init_boot"), 0o755)
    os.chmod(os.path.join(mod_d, "plugins", "ksud_init_boot", "hook.sh"), 0o755)

    base_env = os.environ.copy()
    base_env.update({
        "PABL_MOD_DIR": mod_d,
        "PABL_DATA_DIR": data_d,
        "PABL_RUN_DIR": run_d,
        "PABL_HOST_TEST": "1",
    })

    def write_plugin(root, pid, conf_txt, script_txt, mode=0o755):
        pdir = os.path.join(root, "plugins", pid)
        os.makedirs(pdir, exist_ok=True)
        os.chmod(pdir, 0o755)
        with open(os.path.join(pdir, "plugin.conf"), "w", encoding="utf-8") as f:
            f.write(conf_txt)
        ep = os.path.join(pdir, "hook.sh")
        with open(ep, "w", encoding="utf-8") as f:
            f.write(script_txt)
        os.chmod(ep, mode)
        return pdir

    # 1. User override + insecure perm rejection + path escape rejection
    write_plugin(
        mod_d, "alpha",
        "api_version=1\nname=Alpha Mod\nevents=boot_completed\npriority=200\n",
        "#!/system/bin/sh\n\"$PABL_BIN\" plugin-meta --key who --val mod\nexit 0\n",
    )
    write_plugin(
        data_d, "alpha",
        "api_version=1\nname=Alpha User\nevents=boot_completed\npriority=200\n",
        "#!/system/bin/sh\n\"$PABL_BIN\" plugin-meta --key who --val user_override\n\"$PABL_BIN\" report --level info --code ALPHA_OK \"from override\"\nexit 0\n",
    )
    write_plugin(
        data_d, "bad_perm",
        "api_version=1\nevents=boot_completed\n",
        "#!/system/bin/sh\nexit 0\n",
        mode=0o777,
    )
    write_plugin(
        data_d, "bad_escape",
        "api_version=1\nevents=boot_completed\nentry=../escape.sh\n",
        "#!/system/bin/sh\nexit 0\n",
    )

    r_pl = subprocess.run([pabld_host, "plugins", "list", "--json"], env=base_env,
                          capture_output=True, text=True, check=True)
    plist = {p["id"]: p for p in json.loads(r_pl.stdout)}
    assert "ksud_init_boot" in plist and plist["ksud_init_boot"]["source"] == "module", plist
    assert plist["alpha"]["source"] == "user_override" and plist["alpha"]["valid"] is True, plist["alpha"]
    assert plist["bad_perm"]["valid"] is False and "permissions" in plist["bad_perm"]["invalid_reason"], plist["bad_perm"]
    assert plist["bad_escape"]["valid"] is False and "unsafe" in plist["bad_escape"]["invalid_reason"], plist["bad_escape"]

    # Trigger boot_completed -> alpha override runs and records META
    r_bc = subprocess.run([pabld_host, "plugins", "trigger", "boot_completed", "--plugin", "alpha"],
                          env=base_env, capture_output=True, text=True, check=True)
    assert "ran=1 ok=1" in r_bc.stdout, r_bc.stdout
    plist2 = {p["id"]: p for p in json.loads(subprocess.run(
        [pabld_host, "plugins", "list", "--json"], env=base_env, capture_output=True, text=True, check=True
    ).stdout)}
    assert plist2["alpha"]["state"]["status"] == "OK", plist2["alpha"]
    assert plist2["alpha"]["state"]["meta"].get("who") == "user_override", plist2["alpha"]

    # Disable/enable via plugin_overrides
    subprocess.run([pabld_host, "plugins", "disable", "alpha", "--no-reload"], env=base_env, check=True, capture_output=True)
    plist3 = {p["id"]: p for p in json.loads(subprocess.run(
        [pabld_host, "plugins", "list", "--json"], env=base_env, capture_output=True, text=True, check=True
    ).stdout)}
    assert plist3["alpha"]["enabled"] is False and plist3["alpha"]["has_override"] is True, plist3["alpha"]
    subprocess.run([pabld_host, "plugins", "enable", "alpha", "--no-reload"], env=base_env, check=True, capture_output=True)

    # 2. Control FD verdicts: abort, warn+continue (allow_degrade=1 vs 0), fail_open, timeout pgid kill, shadow_add
    write_plugin(
        data_d, "gate_abort",
        "api_version=1\nevents=ota_pre_start\nfailure_policy=fail_closed\n",
        "#!/system/bin/sh\n\"$PABL_BIN\" report --level error --action abort --code TEST_DENY \"blocked by test\"\nexit 1\n",
    )
    r_ga = subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_start", "--plugin", "gate_abort"],
                          env=base_env, capture_output=True, text=True)
    assert r_ga.returncode != 0 and "aborted=1" in r_ga.stdout and "fail_code=TEST_DENY" in r_ga.stdout, (r_ga.returncode, r_ga.stdout)

    write_plugin(
        data_d, "gate_warn_ok",
        "api_version=1\nevents=ota_pre_start\nfailure_policy=fail_closed\nallow_degrade=1\n",
        "#!/system/bin/sh\n\"$PABL_BIN\" report --level warn --action continue --code NODE_SKIP \"degraded safely\"\nexit 0\n",
    )
    r_gw1 = subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_start", "--plugin", "gate_warn_ok"],
                           env=base_env, capture_output=True, text=True, check=True)
    assert "warn=1 aborted=0" in r_gw1.stdout, r_gw1.stdout

    write_plugin(
        data_d, "gate_warn_strict",
        "api_version=1\nevents=ota_pre_start\nfailure_policy=fail_closed\nallow_degrade=0\n",
        "#!/system/bin/sh\n\"$PABL_BIN\" report --level warn --action continue --code NODE_SKIP \"denied degrade\"\nexit 0\n",
    )
    r_gw2 = subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_start", "--plugin", "gate_warn_strict"],
                           env=base_env, capture_output=True, text=True)
    assert r_gw2.returncode != 0 and "aborted=1" in r_gw2.stdout, (r_gw2.returncode, r_gw2.stdout)

    write_plugin(
        data_d, "gate_open",
        "api_version=1\nevents=ota_pre_start\nfailure_policy=fail_open\n",
        "#!/system/bin/sh\necho \"nonfatal stderr line\" >&2\nexit 2\n",
    )
    r_go = subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_start", "--plugin", "gate_open"],
                          env=base_env, capture_output=True, text=True, check=True)
    assert "warn=1 aborted=0" in r_go.stdout, r_go.stdout

    write_plugin(
        data_d, "gate_timeout",
        "api_version=1\nevents=ota_pre_start\ntimeout_sec=1\nfailure_policy=fail_closed\n",
        "#!/system/bin/sh\nsleep 10 &\nwait\n",
    )
    r_gt = subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_start", "--plugin", "gate_timeout"],
                          env=base_env, capture_output=True, text=True)
    assert r_gt.returncode != 0 and "fail_code=TIMEOUT" in r_gt.stdout, (r_gt.returncode, r_gt.stdout)

    # 3. SHADOW_ADD validation (accept valid dtbo under data_dir, reject reserved boot & outside path)
    shadow_img = os.path.join(data_d, "stock", "slot_a", "dtbo.img")
    with open(shadow_img, "wb") as f:
        f.write(b"DTBO" * 1024)
    outside_img = os.path.join(ptd, "outside.img")
    with open(outside_img, "wb") as f:
        f.write(b"OUTS" * 1024)
    write_plugin(
        data_d, "shadow_tester",
        "api_version=1\nevents=shadow_prepare\nmanaged_partitions=dtbo\n",
        f"#!/system/bin/sh\n"
        f"\"$PABL_BIN\" shadow-add --part boot --file \"{shadow_img}\"\n"
        f"\"$PABL_BIN\" shadow-add --part dtbo --file \"{outside_img}\"\n"
        f"\"$PABL_BIN\" shadow-add --part dtbo --file \"{shadow_img}\"\n"
        f"exit 0\n",
    )
    r_sh = subprocess.run([pabld_host, "plugins", "trigger", "shadow_prepare", "--plugin", "shadow_tester", "--slot", "a"],
                          env=base_env, capture_output=True, text=True, check=True)
    assert "shadows=1" in r_sh.stdout and "part=dtbo" in r_sh.stdout and "part=boot" not in r_sh.stdout, r_sh.stdout

    # managed_partitions conflict check in config-set
    cfg_conflict = os.path.join(ptd, "conflict.conf")
    r_cf = subprocess.run([pabld_host, "config-set", "--config-file", cfg_conflict, "--pinned-partitions", "abl,dtbo"],
                          env=base_env, capture_output=True, text=True)
    assert r_cf.returncode != 0 and "managed by plugin" in (r_cf.stderr + r_cf.stdout), (r_cf.returncode, r_cf.stderr)

    # 4. Built-in ksud_init_boot self-hosting test with mock ksud & target init_boot file
    stock_ib_a = os.path.join(data_d, "stock", "slot_a", "init_boot.img")
    with open(stock_ib_a, "wb") as f:
        f.write(b"ANDROID!" + b"\x11" * 4088)
    mock_ib_b = os.path.join(ptd, "dev_init_boot_b.img")
    with open(mock_ib_b, "wb") as f:
        f.write(b"ANDROID!" + b"\x22" * 4088)
    mock_ksud = os.path.join(ptd, "mock_ksud.sh")
    ksud_trace = os.path.join(ptd, "ksud_trace.txt")
    with open(mock_ksud, "w", encoding="utf-8") as f:
        f.write(
            f"#!/bin/sh\n"
            f"echo \"$*\" >> \"{ksud_trace}\"\n"
            f"if [ \"$1\" = \"boot-info\" ] && [ \"$2\" = \"current-kmi\" ]; then echo android15-6.6; exit 0; fi\n"
            f"if [ \"$1\" = \"boot-patch\" ]; then echo \"patched ok\"; exit 0; fi\n"
            f"exit 1\n"
        )
    os.chmod(mock_ksud, 0o755)
    ksud_env = base_env.copy()
    ksud_env["PABL_KSUD_BIN"] = mock_ksud
    ksud_env["PABL_TEST_INIT_BOOT_DEV"] = mock_ib_b

    r_ks1 = subprocess.run([pabld_host, "plugins", "trigger", "shadow_prepare", "--plugin", "ksud_init_boot", "--slot", "a"],
                           env=ksud_env, capture_output=True, text=True, check=True)
    assert "shadows=1" in r_ks1.stdout and "part=init_boot" in r_ks1.stdout, r_ks1.stdout

    r_ks2 = subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_migrate", "--plugin", "ksud_init_boot", "--slot", "a", "--target-slot", "b"],
                           env=ksud_env, capture_output=True, text=True, check=True)
    assert "ran=1 ok=1 warn=0 aborted=0" in r_ks2.stdout, r_ks2.stdout

    # Missing ksud must fail-closed during ota_pre_migrate
    r_ks_miss = subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_migrate", "--plugin", "ksud_init_boot", "--slot", "a", "--target-slot", "b"],
                               env=base_env, capture_output=True, text=True)
    assert r_ks_miss.returncode != 0 and "fail_code=KSUD_MISSING" in r_ks_miss.stdout, (r_ks_miss.returncode, r_ks_miss.stdout)

    r_ks3 = subprocess.run([pabld_host, "plugins", "trigger", "ota_post_migrate", "--plugin", "ksud_init_boot", "--slot", "a", "--target-slot", "b"],
                           env=ksud_env, capture_output=True, text=True, check=True)
    assert "ran=1 ok=1 warn=0 aborted=0" in r_ks3.stdout, r_ks3.stdout
    stock_ib_b = os.path.join(data_d, "stock", "slot_b", "init_boot.img")
    assert os.path.isfile(stock_ib_b) and os.path.getsize(stock_ib_b) == 4096
    trace_txt = open(ksud_trace, encoding="utf-8").read()
    assert "boot-patch --ota --kmi " in trace_txt and "--flash" in trace_txt, trace_txt

    # 5. Example dtbo_battery_unlock end-to-end test (physical_restore + post_migrate + rollback + active-slot guard)
    shutil.copytree(
        os.path.join(script_dir, "examples", "dtbo_battery_unlock"),
        os.path.join(data_d, "plugins", "dtbo_battery_unlock"),
    )
    dtbo_pdir = os.path.join(data_d, "plugins", "dtbo_battery_unlock")
    os.chmod(dtbo_pdir, 0o755)
    os.chmod(os.path.join(dtbo_pdir, "hook.sh"), 0o755)
    mock_patcher = os.path.join(dtbo_pdir, "patch_dtbo")
    with open(mock_patcher, "w", encoding="utf-8") as f:
        f.write("#!/bin/sh\nprintf 'UNLOCKED' > \"$2\"\ndd if=\"$1\" bs=1 skip=8 >> \"$2\" 2>/dev/null\nexit 0\n")
    os.chmod(mock_patcher, 0o755)

    dtbo_pdata = os.path.join(data_d, "plugin_data", "dtbo_battery_unlock")
    os.makedirs(dtbo_pdata, exist_ok=True)
    with open(os.path.join(dtbo_pdata, "settings.conf"), "w", encoding="utf-8") as f:
        f.write("DTBO_MODE=physical_restore\n")
    stock_dtbo_a_bytes = b"STOCK_A_" + b"\xAA" * 4088
    patched_dtbo_a_bytes = b"UNLOCKED" + b"\xAA" * 4088
    stock_dtbo_b_bytes = b"STOCK_B_" + b"\xBB" * 4088
    with open(os.path.join(dtbo_pdata, "stock_dtbo_a.img"), "wb") as f:
        f.write(stock_dtbo_a_bytes)
    dev_dtbo_a = os.path.join(ptd, "dev_dtbo_a.img")
    dev_dtbo_b = os.path.join(ptd, "dev_dtbo_b.img")
    with open(dev_dtbo_a, "wb") as f:
        f.write(patched_dtbo_a_bytes)
    with open(dev_dtbo_b, "wb") as f:
        f.write(stock_dtbo_b_bytes)

    dtbo_env = base_env.copy()
    dtbo_env["PABL_TEST_DTBO_ACTIVE_DEV"] = dev_dtbo_a
    dtbo_env["PABL_TEST_DTBO_TARGET_DEV"] = dev_dtbo_b

    # Verify block-write refuses active slot without --allow-active-slot
    r_bw_deny = subprocess.run([
        pabld_host, "block-write", "--part", "dtbo", "--slot", "a",
        "--dev", dev_dtbo_a, "--in", os.path.join(dtbo_pdata, "stock_dtbo_a.img")
    ], env={**dtbo_env, "PABL_ACTIVE_SLOT": "a"}, capture_output=True, text=True)
    assert r_bw_deny.returncode != 0 and "allow-active-slot" in r_bw_deny.stderr, r_bw_deny.stderr

    # ota_pre_start -> restores stock_dtbo_a to active device
    subprocess.run([pabld_host, "plugins", "trigger", "ota_pre_start", "--plugin", "dtbo_battery_unlock", "--slot", "a", "--target-slot", "b"],
                   env=dtbo_env, check=True, capture_output=True)
    assert open(dev_dtbo_a, "rb").read() == stock_dtbo_a_bytes

    # ota_migrate_failed -> rolls active device back to patched_dtbo_a
    subprocess.run([pabld_host, "plugins", "trigger", "ota_migrate_failed", "--plugin", "dtbo_battery_unlock", "--slot", "a", "--target-slot", "b"],
                   env=dtbo_env, check=True, capture_output=True)
    assert open(dev_dtbo_a, "rb").read() == patched_dtbo_a_bytes

    # ota_post_migrate -> archives stock_dtbo_b and flashes UNLOCKED dtbo_b
    subprocess.run([pabld_host, "plugins", "trigger", "ota_post_migrate", "--plugin", "dtbo_battery_unlock", "--slot", "a", "--target-slot", "b"],
                   env=dtbo_env, check=True, capture_output=True)
    assert open(os.path.join(dtbo_pdata, "stock_dtbo_b.img"), "rb").read() == stock_dtbo_b_bytes
    assert open(dev_dtbo_b, "rb").read() == b"UNLOCKED" + b"\xBB" * 4088

    # dtbo shadow mode + graceful degrade on rc=42
    with open(os.path.join(dtbo_pdata, "settings.conf"), "w", encoding="utf-8") as f:
        f.write("DTBO_MODE=shadow\nDEGRADE_ON_NODE_MISSING=1\n")
    r_dt_sh = subprocess.run([pabld_host, "plugins", "trigger", "shadow_prepare", "--plugin", "dtbo_battery_unlock", "--slot", "a"],
                             env=dtbo_env, capture_output=True, text=True, check=True)
    assert "shadows=1" in r_dt_sh.stdout and "part=dtbo" in r_dt_sh.stdout, r_dt_sh.stdout
    with open(mock_patcher, "w", encoding="utf-8") as f:
        f.write("#!/bin/sh\nexit 42\n")
    os.chmod(mock_patcher, 0o755)
    with open(dev_dtbo_b, "wb") as f:
        f.write(stock_dtbo_b_bytes)
    r_dt_deg = subprocess.run([pabld_host, "plugins", "trigger", "ota_post_migrate", "--plugin", "dtbo_battery_unlock", "--slot", "a", "--target-slot", "b"],
                              env=dtbo_env, capture_output=True, text=True, check=True)
    assert "warn=1 aborted=0" in r_dt_deg.stdout, r_dt_deg.stdout
    assert open(dev_dtbo_b, "rb").read() == stock_dtbo_b_bytes

    # External `pabld report` over Unix socket
    rep_sock = os.path.join(ptd, "report.sock")
    got_rep = []
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(rep_sock)
    srv.listen(2)
    def _rep_srv():
        c, _ = srv.accept()
        got_rep.append(c.recv(512).decode("utf-8", errors="replace").strip())
        c.sendall(b"OK\n")
        c.close()
        srv.close()
    th_rep = threading.Thread(target=_rep_srv, daemon=True)
    th_rep.start()
    subprocess.run([
        pabld_host, "report", "--plugin", "alpha", "--event", "boot_completed",
        "--level", "warn", "--code", "EXT_WARN", "--sock", rep_sock, "hello", "daemon"
    ], env=base_env, check=True, capture_output=True)
    th_rep.join(timeout=3)
    assert got_rep and got_rep[0].startswith("PLUGIN_REPORT external alpha boot_completed warn continue EXT_WARN hello daemon"), got_rep

    # 6. Plugin config-get/set (shell-safe quoting + schema), web-read (base64 + symlink escape), and shell notify
    plist_dtbo = {p["id"]: p for p in json.loads(subprocess.run(
        [pabld_host, "plugins", "list", "--json"], env=base_env, capture_output=True, text=True, check=True
    ).stdout)}
    assert plist_dtbo["dtbo_battery_unlock"]["has_schema"] is True, plist_dtbo["dtbo_battery_unlock"]
    assert plist_dtbo["dtbo_battery_unlock"]["has_web_ui"] is True, plist_dtbo["dtbo_battery_unlock"]

    tricky_val = "foo'bar $(touch /tmp/pabl_should_not_exist) baz"
    subprocess.run([
        pabld_host, "plugins", "config-set", "dtbo_battery_unlock", "--no-reload",
        "--set", "DTBO_MODE=shadow",
        "--set", f"PATCH_CMD={tricky_val}",
        "--set", "NOTIFY_ON_EVENT=1",
    ], env=base_env, check=True, capture_output=True, text=True)

    r_cg = subprocess.run([pabld_host, "plugins", "config-get", "dtbo_battery_unlock", "--json"],
                          env=base_env, capture_output=True, text=True, check=True)
    cg = json.loads(r_cg.stdout)
    assert cg["has_schema"] is True and cg["has_web_ui"] is True, cg
    schema_obj = json.loads(base64.b64decode(cg["schema_b64"]).decode("utf-8"))
    assert len(schema_obj["fields"]) >= 3, schema_obj
    assert cg["values"]["PATCH_CMD"] == tricky_val, cg["values"]

    # Verify POSIX sh sourcing settings.conf preserves literal value without executing $(...)
    sh_val = subprocess.run(
        ["sh", "-c", f'. "{os.path.join(dtbo_pdata, "settings.conf")}"; printf "%s" "$PATCH_CMD"'],
        capture_output=True, text=True, check=True
    ).stdout
    assert sh_val == tricky_val, (sh_val, tricky_val)
    assert not os.path.exists("/tmp/pabl_should_not_exist")

    # Reject invalid setting key
    r_bad_k = subprocess.run([
        pabld_host, "plugins", "config-set", "dtbo_battery_unlock", "--no-reload",
        "--set", "BAD-KEY=1"
    ], env=base_env, capture_output=True, text=True)
    assert r_bad_k.returncode != 0, r_bad_k.stdout

    # web-read returns valid base64 HTML, and symlink escape is blocked
    r_wr = subprocess.run([pabld_host, "plugins", "web-read", "dtbo_battery_unlock"],
                          env=base_env, capture_output=True, text=True, check=True)
    decoded_html = base64.b64decode(r_wr.stdout.strip()).decode("utf-8")
    assert "PablPluginBridge" in decoded_html and "DTBO Battery Unlock" in decoded_html
    sym_pdir = write_plugin(data_d, "sym_web", "api_version=1\nevents=boot_completed\n", "#!/system/bin/sh\nexit 0\n")
    os.makedirs(os.path.join(sym_pdir, "web"), exist_ok=True)
    os.symlink("/etc/passwd", os.path.join(sym_pdir, "web", "index.html"))
    r_wr_bad = subprocess.run([pabld_host, "plugins", "web-read", "sym_web"],
                              env=base_env, capture_output=True, text=True)
    assert r_wr_bad.returncode != 0 and "escapes" in r_wr_bad.stderr, (r_wr_bad.returncode, r_wr_bad.stderr)

    # Mock /system/bin/cmd notification post: verify exact MessagingStyle argv via CLI and Control FD NOTIFY
    notify_log = os.path.join(ptd, "notify_args.log")
    mock_cmd = os.path.join(ptd, "mock_cmd.sh")
    with open(mock_cmd, "w", encoding="utf-8") as f:
        f.write(f"#!/bin/sh\nfor a in \"$@\"; do printf '%s|' \"$a\"; done >> \"{notify_log}\"\nprintf '\\n' >> \"{notify_log}\"\nexit 0\n")
    os.chmod(mock_cmd, 0o755)

    subprocess.run([
        pabld_host, "notify", "--title", "PABL:Title", "--tag", "pabl_test_tag",
        "--cmd", mock_cmd, "--force", "OTA", "done", "中文测试"
    ], env=base_env, check=True, capture_output=True, text=True)
    n_lines = open(notify_log, encoding="utf-8").read().splitlines()
    assert len(n_lines) == 1, n_lines
    parts = n_lines[0].split("|")
    assert parts[0:6] == ["notification", "post", "-t", "PABL:Title", "-S", "messaging"], parts
    assert parts[6] == "--conversation" and re.match(r"^\d\d-\d\d \d\d:\d\d$", parts[7]), parts
    assert parts[8] == "--message" and parts[9] == "PABL-Title:OTA done 中文测试", parts
    assert parts[10] == "pabl_test_tag" and parts[11] == "PABL:Title", parts

    # Trigger dtbo_battery_unlock with PABL_NOTIFY_CMD -> verifies Control FD NOTIFY path
    with open(os.path.join(dtbo_pdata, "settings.conf"), "w", encoding="utf-8") as f:
        f.write("DTBO_MODE=shadow\nDEGRADE_ON_NODE_MISSING=1\nNOTIFY_ON_EVENT=1\n")
    dtbo_notify_env = {**dtbo_env, "PABL_NOTIFY_CMD": mock_cmd}
    subprocess.run([
        pabld_host, "plugins", "trigger", "ota_post_migrate",
        "--plugin", "dtbo_battery_unlock", "--slot", "a", "--target-slot", "b"
    ], env=dtbo_notify_env, check=True, capture_output=True, text=True)
    n_lines2 = open(notify_log, encoding="utf-8").read().splitlines()
    assert len(n_lines2) == 2 and "pabl_plugin_dtbo_battery_unlock" in n_lines2[1], n_lines2

    # 7. Plugin ZIP installer (flat + wrapped folder, prop validation, ELF/customize auto-0755, rollback, remove, list-dir --ext, stage-b64 --target plugin)
    import zipfile as _zf
    def make_zip(path, entries):
        with _zf.ZipFile(path, "w", _zf.ZIP_DEFLATED) as zf:
            for name, content in entries.items():
                zi = _zf.ZipInfo(name)
                zi.external_attr = 0  # simulate Windows ZIP without UNIX exec bits
                zf.writestr(zi, content)

    # 7a. Wrapped-folder ZIP with CRLF customize.sh and raw ELF binary (auto-0755 + non-interactive stdin EOF)
    wrapped_zip = os.path.join(ptd, "zip_demo_v1.zip")
    make_zip(wrapped_zip, {
        "zip_demo/pabl-fb-ota-plugin.prop": "id=zip_demo\r\napi_version=1\r\nname=ZIP Demo\r\nversion=1.0.0\r\n",
        "zip_demo/plugin.conf": "api_version=1\r\nname=ZIP Demo\r\nversion=1.0.0\r\nevents=boot_completed\r\nentry=hook.sh\r\n",
        "zip_demo/hook.sh": "#!/system/bin/sh\r\n\"$PABL_BIN\" plugin-meta --key ver --val 1.0.0\r\nexit 0\r\n",
        "zip_demo/native_tool": b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 24,
        "zip_demo/customize.sh": (
            "#!/system/bin/sh\r\n"
            "test \"$PABL_NONINTERACTIVE\" = \"1\" || exit 10\r\n"
            "if read _line; then exit 11; fi\r\n"
            "echo \"installed v1\" > \"$PABL_PLUGIN_DATA_DIR/bootstrapped.txt\"\r\n"
            "echo \"bootstrap_ok_v1\"\r\n"
            "exit 0\r\n"
        ),
    })
    r_inst1 = subprocess.run([pabld_host, "plugins", "install", wrapped_zip, "--no-reload"],
                             env=base_env, capture_output=True, text=True, check=True)
    for stage_tok in (
        "Reading plugin archive",
        "Decompressing module",
        "Copying content to user plugin directory",
        "Running installation script",
        "bootstrap_ok_v1",
        "Installation script completed successfully",
        "OK: installed plugin 'zip_demo'",
    ):
        assert stage_tok in r_inst1.stdout, f"Missing '{stage_tok}' in install output:\n{r_inst1.stdout}"
    # Verify real-time incremental stdout streaming (tick 1 arrives before customize.sh finishes)
    stream_zip = os.path.join(ptd, "zip_stream.zip")
    make_zip(stream_zip, {
        "pabl-fb-ota-plugin.prop": "id=zip_stream\napi_version=1\nversion=1.0.0\n",
        "plugin.conf": "api_version=1\nversion=1.0.0\nevents=boot_completed\n",
        "hook.sh": "#!/system/bin/sh\nexit 0\n",
        "customize.sh": "#!/system/bin/sh\necho stream_tick_1\nsleep 0.4\necho stream_tick_2\nexit 0\n",
    })
    sp = subprocess.Popen(
        [pabld_host, "plugins", "install", stream_zip, "--no-reload"],
        env=base_env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1,
    )
    seen_tick1_while_running = False
    stream_lines = []
    for sline in sp.stdout:
        stream_lines.append(sline.strip())
        if "stream_tick_1" in sline and sp.poll() is None:
            seen_tick1_while_running = True
    sp_rc = sp.wait(timeout=10)
    sp_err = sp.stderr.read()
    assert sp_rc == 0, (sp_rc, stream_lines, sp_err)
    assert seen_tick1_while_running, f"Expected stream_tick_1 before process exit; got: {stream_lines}"
    assert any("stream_tick_2" in l for l in stream_lines), stream_lines
    subprocess.run([pabld_host, "plugins", "remove", "zip_stream", "--purge-data", "--no-reload"],
                   env=base_env, check=True, capture_output=True)
    zd_dir = os.path.join(data_d, "plugins", "zip_demo")
    assert (os.stat(os.path.join(zd_dir, "customize.sh")).st_mode & 0o777) == 0o755
    assert (os.stat(os.path.join(zd_dir, "hook.sh")).st_mode & 0o777) == 0o755
    assert (os.stat(os.path.join(zd_dir, "native_tool")).st_mode & 0o777) == 0o755
    assert open(os.path.join(data_d, "plugin_data", "zip_demo", "bootstrapped.txt")).read().strip() == "installed v1"

    # 7b. Upgrade ZIP with failing customize.sh -> must roll back cleanly to v1.0.0!
    bad_upg_zip = os.path.join(ptd, "zip_demo_v2_fail.zip")
    make_zip(bad_upg_zip, {
        "pabl-fb-ota-plugin.prop": "id=zip_demo\napi_version=1\nversion=2.0.0\n",
        "plugin.conf": "api_version=1\nversion=2.0.0\nevents=boot_completed\n",
        "hook.sh": "#!/system/bin/sh\nexit 0\n",
        "customize.sh": "#!/system/bin/sh\necho \"boom\"\nexit 9\n",
    })
    r_inst_fail = subprocess.run([pabld_host, "plugins", "install", bad_upg_zip, "--no-reload"],
                                 env=base_env, capture_output=True, text=True)
    assert r_inst_fail.returncode != 0 and "rc=9" in r_inst_fail.stderr, (r_inst_fail.returncode, r_inst_fail.stderr)
    assert "version=1.0.0" in open(os.path.join(zd_dir, "plugin.conf")).read()

    # 7c. Missing prop, traversal path, and symlink entry must all be rejected
    no_prop_zip = os.path.join(ptd, "no_prop.zip")
    make_zip(no_prop_zip, {"plugin.conf": "api_version=1\nevents=boot_completed\n", "hook.sh": "#!/system/bin/sh\nexit 0\n"})
    r_np = subprocess.run([pabld_host, "plugins", "install", no_prop_zip, "--no-reload"], env=base_env, capture_output=True, text=True)
    assert r_np.returncode != 0 and "pabl-fb-ota-plugin.prop" in r_np.stderr, r_np.stderr

    trav_zip = os.path.join(ptd, "trav.zip")
    make_zip(trav_zip, {"pabl-fb-ota-plugin.prop": "id=evil\napi_version=1\n", "../evil.sh": "bad"})
    r_tr = subprocess.run([pabld_host, "plugins", "install", trav_zip, "--no-reload"], env=base_env, capture_output=True, text=True)
    assert r_tr.returncode != 0 and "unsafe path" in r_tr.stderr, r_tr.stderr

    sym_zip = os.path.join(ptd, "sym.zip")
    with _zf.ZipFile(sym_zip, "w") as zf:
        zi = _zf.ZipInfo("evil_link")
        zi.external_attr = (0o120777 << 16)
        zf.writestr(zi, "/etc/passwd")
    r_sy = subprocess.run([pabld_host, "plugins", "install", sym_zip, "--no-reload"], env=base_env, capture_output=True, text=True)
    assert r_sy.returncode != 0 and "symlink" in r_sy.stderr, r_sy.stderr

    # 7d. list-dir --ext .zip & stage-b64 --target plugin & plugins remove
    ld_dir = os.path.join(ptd, "ld_zip_test")
    os.makedirs(ld_dir, exist_ok=True)
    open(os.path.join(ld_dir, "a.zip"), "wb").write(b"PK")
    open(os.path.join(ld_dir, "b.img"), "wb").write(b"IM")
    r_ldz = subprocess.run([pabld_host, "list-dir", "--json", "--ext", ".zip", ld_dir], capture_output=True, text=True, check=True)
    ldz_names = [e["name"] for e in json.loads(r_ldz.stdout)["entries"]]
    assert ldz_names == ["a.zip"], ldz_names

    raw_z = open(wrapped_zip, "rb").read()
    zb64 = base64.b64encode(raw_z).decode("ascii")
    st_work = os.path.join(ptd, "stage_work")
    subprocess.run([pabld_host, "stage-b64", "--target", "plugin", "--work-dir", st_work, "--begin-stdin"],
                   input=zb64, text=True, check=True, capture_output=True)
    subprocess.run([pabld_host, "stage-b64", "--target", "plugin", "--work-dir", st_work, "--commit"],
                   check=True, capture_output=True)
    assert open(os.path.join(st_work, "plugin_stage.zip"), "rb").read() == raw_z

    subprocess.run([pabld_host, "plugins", "remove", "zip_demo", "--purge-data", "--no-reload"],
                   env=base_env, check=True, capture_output=True)
    assert not os.path.exists(zd_dir) and not os.path.exists(os.path.join(data_d, "plugin_data", "zip_demo"))
cust_txt = open(os.path.join(stage_dir, "customize.sh"), encoding="utf-8").read()
for req_tok in ("ota-check", "MODULE_HOT_INSTALL_REQUEST=true", "MODULE_HOT_RUN_SCRIPT=hotinstall.sh", "KSU_HAS_HOT_INSTALL", "update_manifest_url=https://raw.githubusercontent.com/WASDDestroy/post-abl-fastboot/main/update.json"):
    assert req_tok in cust_txt, f"Missing '{req_tok}' in customize.sh"

def load_locale(path):
    txt = open(path, encoding="utf-8").read()
    m = re.search(r"register\([^,]+,\s*(\{.*\})\s*\)\s*;?", txt, re.S)
    assert m, f"Cannot parse locale bundle: {path}"
    return json.loads(m.group(1))

en = load_locale(os.path.join(webroot, "locales", "en.js"))
zh = load_locale(os.path.join(webroot, "locales", "zh-CN.js"))
assert set(en.keys()) == set(zh.keys()), (
    f"Locale key mismatch: en-zh={set(en)-set(zh)} zh-en={set(zh)-set(en)}"
)

html = open(os.path.join(webroot, "index.html"), encoding="utf-8").read()
for removed_tok in ("writeManualHint", "dismissHint", "clearHint", "m_code", "m_name", "resolve-local-file"):
    assert removed_tok not in html, f"Removed token still present in index.html: {removed_tok}"
for required_tok in ("fetch-url", "extractGithubProxyPrefix", "ksuSpawn", "runPabldStream"):
    assert required_tok in html, f"Required token missing in index.html: {required_tok}"

used_keys = set(re.findall(r'data-i18n(?:-[a-z-]+)?="([^"]+)"', html))
used_keys |= set(re.findall(r'\bt\(\s*"([^"]+)"', html))
used_keys |= set(re.findall(r'\bsetMsgKey\(\s*"([^"]+)"', html))
used_keys.add("page.title")  # referenced inside i18n.js
missing_en = used_keys - set(en.keys())
missing_zh = used_keys - set(zh.keys())
unused_en = set(en.keys()) - used_keys
unused_zh = set(zh.keys()) - used_keys
assert not missing_en and not missing_zh, (
    f"Missing i18n keys: en={missing_en} zh={missing_zh}"
)
assert not unused_en and not unused_zh, (
    f"Unused i18n keys: en={unused_en} zh={unused_zh}"
)

assert "gConfig.ksud_restore_init_boot" in html, "Banner must be gated on gConfig.ksud_restore_init_boot"
m_rcs = re.search(r"function\s+renderConfigStatus\s*\([^)]*\)\s*\{([^}]*)", html)
assert m_rcs and "renderKsuBanner()" in m_rcs.group(1), "renderKsuBanner() must be called inside renderConfigStatus()"
assert 'LICENSE_NOTICE_LS_KEY = "pabl_ota_license_notice_ack_v1"' in html, "Missing LICENSE_NOTICE_LS_KEY in index.html"
assert "LICENSE_NOTICE_DELAY_SEC = 10" in html, "First-open license notice must enforce 10s delay"
assert 'id="license_modal"' in html and "maybeShowFirstOpenLicenseNotice();" in html, "Missing first-open license notice modal hook"
m_rdu = re.search(r"function\s+renderDynamicUi\s*\([^)]*\)\s*\{([^}]*)", html)
assert m_rdu and "renderLicenseNoticeModal()" in m_rdu.group(1), "renderLicenseNoticeModal() must be called inside renderDynamicUi()"

forbidden_locale_terms = (
    "misc+0x1000",
    "misc+0x2000",
    "0x7FF000",
    "RO shadow",
    "只读影子",
    "pinned_partitions",
    "ksud_patch_ota",
    "boot-restore",
    "SAF",
)
for lang, bundle in (("en", en), ("zh-CN", zh)):
    for key, val in bundle.items():
        for term in forbidden_locale_terms:
            assert term not in val, f"Technical detail '{term}' leaked in {lang}[{key}]: {val}"

print(f"test_config_policy & i18n_parity & webui_init & list_dir & fetch_url & hot_install: ALL PASSED ({len(en)} locale keys, {len(used_keys)} used keys)")
PY

echo "[5/5] Verifying ELF symbols & BTI and packaging ZIP..."
READELF_BIN="$(command -v llvm-readelf || echo "${NDK_BIN}/llvm-readelf")"
"$READELF_BIN" -n "$STAGE_DIR/bin/pabl_ue_shim" "$STAGE_DIR/lib64/libpabl_ue_hook.so" "$STAGE_DIR/bin/pabld" | grep -E "File:|BTI|PAC" || true
"$READELF_BIN" -Ws "$STAGE_DIR/lib64/libpabl_ue_hook.so" | grep "_ZN4aidl7android8hardware4boot13BpBootControl17setActiveBootSlotEi"
"$READELF_BIN" -Ws "$STAGE_DIR/lib64/libpabl_ue_hook.so" | grep "_ZN4aidl7android8hardware4boot13BpBootControl19setSlotAsUnbootableEi"
"$READELF_BIN" -Ws "$STAGE_DIR/lib64/libpabl_ue_hook.so" | grep "_ZN7android6binder20LazyServiceRegistrar11getInstanceEv"

if [[ -e "$STAGE_DIR/system" ]]; then
    echo "ERROR: $STAGE_DIR/system must not exist (zero-metamodule layout required)." >&2
    exit 1
fi

chmod 0755 "$STAGE_DIR/bin/pabld" "$STAGE_DIR/bin/pabl_ue_shim" \
    "$STAGE_DIR/hotinstall.sh" "$STAGE_DIR/post-fs-data.sh" "$STAGE_DIR/service.sh" \
    "$STAGE_DIR/customize.sh" "$STAGE_DIR/uninstall.sh"
chmod 0644 "$STAGE_DIR/lib64/libpabl_ue_hook.so" "$STAGE_DIR/module.prop" "$STAGE_DIR/sepolicy.rule"
for legal_file in LICENSE THIRD_PARTY_NOTICES.md; do
    if [[ -f "$STAGE_DIR/$legal_file" ]]; then
        chmod 0644 "$STAGE_DIR/$legal_file"
    fi
done
find "$STAGE_DIR/webroot" -type d -exec chmod 0755 {} +
find "$STAGE_DIR/webroot" -type f -exec chmod 0644 {} +
if [[ -d "$STAGE_DIR/plugins" ]]; then
    find "$STAGE_DIR/plugins" -type d -exec chmod 0755 {} +
    find "$STAGE_DIR/plugins" -type f -exec chmod 0644 {} +
    find "$STAGE_DIR/plugins" -type f -name '*.sh' -exec chmod 0755 {} +
fi

ZIP_PATH="$OUT_DIR/pabl_ota_bridge.zip"
rm -f "$ZIP_PATH"
(cd "$STAGE_DIR" && python3 -c "
import os, sys, zipfile
out = '$ZIP_PATH'
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED) as zf:
    for root, dirs, files in os.walk('.'):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(root, f)
            arc = os.path.relpath(p, '.').replace(os.sep, '/')
            zf.write(p, arc)
with zipfile.ZipFile(out, 'r') as zf:
    names = zf.namelist()
    bad = [n for n in names if n.startswith('system/')]
    if bad:
        print('ERROR: unexpected system/ entries in zip:', bad, file=sys.stderr)
        sys.exit(1)
    required = {
        'bin/pabld',
        'bin/pabl_ue_shim',
        'lib64/libpabl_ue_hook.so',
        'hotinstall.sh',
        'plugins/ksud_init_boot/plugin.conf',
        'plugins/ksud_init_boot/hook.sh',
        'webroot/index.html',
        'webroot/i18n.js',
        'webroot/locales/en.js',
        'webroot/locales/zh-CN.js',
        'LICENSE',
        'THIRD_PARTY_NOTICES.md',
    }
    if 'bin/pabl_otad' in names:
        print('ERROR: stale bin/pabl_otad entry found in zip', file=sys.stderr)
        sys.exit(1)
    missing = required - set(names)
    if missing:
        print('ERROR: missing required entries in zip:', sorted(missing), file=sys.stderr)
        sys.exit(1)
    prop_txt = zf.read('module.prop').decode('utf-8')
    import re as _re
    if not _re.search(r'^archVer=[1-9][0-9]*$', prop_txt, _re.M):
        print('ERROR: missing valid archVer in packaged module.prop', file=sys.stderr)
        sys.exit(1)
print('Created', out, os.path.getsize(out), 'bytes (verified zero system/ entries)')
")

COMMON_OUT="$REPO_ROOT/output/target/common"
mkdir -p "$COMMON_OUT"
cp -f "$ZIP_PATH" "$COMMON_OUT/pabl_ota_bridge.zip"
echo "Synced $COMMON_OUT/pabl_ota_bridge.zip"
