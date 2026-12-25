#!/usr/bin/env python3
"""
Verify rebuilt PABL-FB Android boot images and UEFI FD payloads
against declarative per-device profiles under config/devices/<soc>/<device>.json.
"""

from __future__ import annotations

import argparse
import contextlib
import gzip
import hashlib
import io
import json
import lzma
import re
import struct
import sys
import tempfile
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "output"
SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import device_config  # noqa: E402
import gpt_tool  # noqa: E402

UNPACKED = ROOT / "unpacked_uefi_app"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def parse_bootimg(path: Path) -> dict:
    raw = path.read_bytes()
    magic = raw[:8]
    assert magic == b"ANDROID!", f"{path.name}: invalid magic {magic!r}"
    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from("<IIII", raw, 8)
    header_version = struct.unpack_from("<I", raw, 40)[0]
    page_size = 4096
    kernel_off = align_up(header_size, page_size) if header_size else page_size
    if kernel_off == 0:
        kernel_off = page_size
    kernel_blob = raw[kernel_off : kernel_off + kernel_size]
    assert len(kernel_blob) == kernel_size, f"{path.name}: truncated kernel payload"
    payload = gzip.decompress(kernel_blob)
    return {
        "file": str(path),
        "total_size": len(raw),
        "sha256": sha256_bytes(raw),
        "header_version": header_version,
        "header_size": header_size,
        "os_version_raw": f"0x{os_version:08x}",
        "kernel_size": kernel_size,
        "ramdisk_size": ramdisk_size,
        "decompressed_size": len(payload),
        "payload": payload,
    }


def check_bootshim(bootshim: bytes, expected_base: int, expected_size: int) -> dict:
    assert len(bootshim) == 0x70, f"Expected 0x70 bytes BootShim, got {len(bootshim)}"
    assert bootshim[0x38:0x3C] == b"ARM\x64", f"Missing ARM64 magic in BootShim: {bootshim[0x38:0x3C]!r}"
    u32s = struct.unpack("<" + "I" * (len(bootshim) // 4), bootshim)
    u64s = [struct.unpack_from("<Q", bootshim, i)[0] for i in range(0, len(bootshim) - 7, 4)]
    has_base = (expected_base in u32s) or (expected_base in u64s)
    has_size = (expected_size in u32s) or (expected_size in u64s)
    assert has_base and has_size, (
        f"BootShim missing 0x{expected_base:08x} / 0x{expected_size:08x} constants"
    )

    ref_bs = UNPACKED / "BootShim.bin"
    check_ref = (
        ref_bs.exists()
        and expected_base == 0xFF300000
        and expected_size == 0x00400000
    )
    ref_sha = sha256_bytes(ref_bs.read_bytes()) if check_ref else None
    cur_sha = sha256_bytes(bootshim)
    return {
        "size": len(bootshim),
        "sha256": cur_sha,
        "matches_ref_bootshim": (cur_sha == ref_sha) if ref_sha else None,
        "ref_sha256": ref_sha,
    }


def parse_sections(body: bytes) -> list:
    res = []
    off = 0
    while off + 4 <= len(body):
        s_size = int.from_bytes(body[off : off + 3], "little")
        s_type = body[off + 3]
        hdr_sz = 4
        if s_size == 0xFFFFFF:
            if off + 8 > len(body):
                break
            s_size = struct.unpack_from("<I", body, off + 4)[0]
            hdr_sz = 8
        if s_size < hdr_sz or off + s_size > len(body):
            break
        res.append({"type": s_type, "data": body[off + hdr_sz : off + s_size]})
        off = align_up(off + s_size, 4)
    return res


def parse_fv(fv_bytes: bytes) -> dict:
    sig = fv_bytes[0x28:0x2C]
    assert sig == b"_FVH", f"Invalid FV signature {sig!r}"
    fv_len = struct.unpack_from("<Q", fv_bytes, 0x20)[0]
    hdr_len = struct.unpack_from("<H", fv_bytes, 0x30)[0]
    assert fv_len <= len(fv_bytes), f"FV length {fv_len} > buffer {len(fv_bytes)}"

    off = align_up(hdr_len, 8)
    files = []
    while off + 24 <= fv_len:
        hdr = fv_bytes[off : off + 24]
        if hdr == b"\xff" * 24 or hdr == b"\x00" * 24:
            break
        f_guid = str(uuid.UUID(bytes_le=hdr[:16]))
        f_type = hdr[18]
        f_attr = hdr[19]
        f_size = int.from_bytes(hdr[20:23], "little")
        hdr_sz = 24
        if f_attr & 0x01:
            if off + 32 > fv_len:
                break
            f_size = struct.unpack_from("<Q", fv_bytes, off + 24)[0]
            hdr_sz = 32
        if f_size < hdr_sz or off + f_size > fv_len:
            break

        body = fv_bytes[off + hdr_sz : off + f_size]
        sections = parse_sections(body)
        ui = next(
            (s["data"].decode("utf-16le", "ignore").rstrip("\x00") for s in sections if s["type"] == 0x15),
            "",
        )
        files.append({
            "guid": f_guid,
            "type": f_type,
            "size": f_size,
            "ui": ui,
            "sections": sections,
        })
        off = align_up(off + f_size, 8)

    return {
        "fv_length": fv_len,
        "file_count": len(files),
        "files": files,
    }


def extract_inner_fv(fd_bytes: bytes) -> tuple[dict, dict, bytes]:
    outer = parse_fv(fd_bytes)
    comp_guid = "9e21fd93-9c72-4c15-8c4b-e77f1db2d792"
    comp_file = next((f for f in outer["files"] if f["guid"] == comp_guid), None)
    assert comp_file is not None, "Missing compressed FvMain container FFS in outer FV"
    guid_sec = next((s for s in comp_file["sections"] if s["type"] == 0x02), None)
    assert guid_sec is not None, "Missing EFI_SECTION_GUID_DEFINED in outer FV"
    sec_guid = str(uuid.UUID(bytes_le=guid_sec["data"][:16]))
    data_offset, _attrs = struct.unpack_from("<HH", guid_sec["data"], 16)
    lzma_blob = guid_sec["data"][data_offset - 4 :]
    inner_stream = lzma.decompress(lzma_blob)
    inner_secs = parse_sections(inner_stream)
    fv_sec = next((s for s in inner_secs if s["type"] == 0x17), None)
    assert fv_sec is not None, f"Missing FV_IMAGE section inside LZMA stream (guid={sec_guid})"
    inner = parse_fv(fv_sec["data"])
    return outer, inner, fv_sec["data"]


def has_arm64_movz_imm16(pe: bytes, imm16: int) -> bool:
    target = 0x52800000 | ((imm16 & 0xFFFF) << 5)
    for off in range(0, len(pe) - 3, 4):
        insn = struct.unpack_from("<I", pe, off)[0]
        if (insn & 0xFFFFFFE0) == target:
            return True
    return False


def has_le_u32(pe: bytes, val: int) -> bool:
    return struct.pack("<I", val) in pe


def has_arm64_lt_30000(pe: bytes) -> bool:
    if (
        has_arm64_movz_imm16(pe, 30000)
        or has_arm64_movz_imm16(pe, 29999)
        or has_le_u32(pe, 30000)
    ):
        return True
    movz64_target = 0xD2800000 | ((30000 & 0xFFFF) << 5)
    cmp_1875 = 0xF100001F | (1875 << 10)
    for off in range(0, len(pe) - 7, 4):
        insn1 = struct.unpack_from("<I", pe, off)[0]
        if (insn1 & 0xFFFFFFE0) == movz64_target:
            return True
        if (insn1 & 0xFFFFFC00) == 0xD344FC00:
            rd1 = insn1 & 0x1F
            for d in (4, 8):
                if off + d + 4 <= len(pe):
                    insn2 = struct.unpack_from("<I", pe, off + d)[0]
                    if (insn2 & 0xFFFFFC1F) == cmp_1875 and ((insn2 >> 5) & 0x1F) == rd1:
                        return True
    return False


def check_mem_pair(pe: bytes, addr: int, length: int) -> bool:
    return struct.pack("<QQ", addr, length) in pe


def raw_to_rva_pe(pe: bytes, raw_off: int) -> int:
    e_lfanew = struct.unpack_from("<I", pe, 0x3C)[0]
    nsec = struct.unpack_from("<H", pe, e_lfanew + 6)[0]
    opt_sz = struct.unpack_from("<H", pe, e_lfanew + 20)[0]
    sh = e_lfanew + 24 + opt_sz
    for i in range(nsec):
        off = sh + i * 40
        _vsz, rva, rsz, rptr = struct.unpack_from("<4I", pe, off + 8)
        if rptr <= raw_off < rptr + rsz:
            return rva + (raw_off - rptr)
    return raw_off


def find_adrp_add_refs(pe: bytes, target_rva: int) -> list[int]:
    e_lfanew = struct.unpack_from("<I", pe, 0x3C)[0]
    nsec = struct.unpack_from("<H", pe, e_lfanew + 6)[0]
    opt_sz = struct.unpack_from("<H", pe, e_lfanew + 20)[0]
    sh = e_lfanew + 24 + opt_sz
    text_rva, text_rsz, text_ptr = 0, 0, 0
    for i in range(nsec):
        off = sh + i * 40
        name = pe[off : off + 8].rstrip(b"\x00")
        if name == b".text":
            _vsz, text_rva, text_rsz, text_ptr = struct.unpack_from("<4I", pe, off + 8)
            break
    assert text_rsz > 0, "Missing .text section in PE"
    refs = []
    target_page = target_rva & ~0xFFF
    target_lo = target_rva & 0xFFF
    for rel in range(0, text_rsz - 8, 4):
        insn1 = struct.unpack_from("<I", pe, text_ptr + rel)[0]
        if (insn1 & 0x9F000000) != 0x90000000:
            continue
        rd = insn1 & 0x1F
        imm21 = (((insn1 >> 5) & 0x7FFFF) << 2) | ((insn1 >> 29) & 3)
        if imm21 & (1 << 20):
            imm21 -= 1 << 21
        pc_rva = text_rva + rel
        page = (pc_rva & ~0xFFF) + (imm21 << 12)
        if page != target_page:
            continue
        for d in range(4, 24, 4):
            if rel + d + 4 > text_rsz:
                break
            insn2 = struct.unpack_from("<I", pe, text_ptr + rel + d)[0]
            if (insn2 & 0xFF800000) == 0x91000000:
                rd2 = insn2 & 0x1F
                rn2 = (insn2 >> 5) & 0x1F
                sh2 = (insn2 >> 22) & 1
                imm12 = ((insn2 >> 10) & 0xFFF) << (12 if sh2 else 0)
                if rd2 == rd and rn2 == rd and imm12 == target_lo:
                    refs.append(pc_rva)
                    break
    return refs


def has_arm64_dc_cvac(pe: bytes) -> bool:
    for off in range(0, len(pe) - 3, 4):
        insn = struct.unpack_from("<I", pe, off)[0]
        if (insn & 0xFFFFFFE0) == 0xD50B7A20:
            return True
    return False


def verify_bds_linuxloader_only(bds_pe: bytes) -> dict:
    bl_raw = bds_pe.find("Bootloader Menu".encode("utf-16le") + b"\x00\x00")
    assert bl_raw >= 0, "BdsDxe missing 'Bootloader Menu' boot option label"
    bl_rva = raw_to_rva_pe(bds_pe, bl_raw)
    bl_refs = find_adrp_add_refs(bds_pe, bl_rva)
    assert bl_refs, f"BdsDxe has no ADRP+ADD ref to 'Bootloader Menu' (RVA 0x{bl_rva:x})"

    disabled_labels = ["Internal Storage", "USB Storage", "PXE Network", "FFU Loader"]
    disabled_status = {}
    for lbl in disabled_labels:
        raw_off = bds_pe.find(lbl.encode("utf-16le") + b"\x00\x00")
        if raw_off < 0:
            disabled_status[lbl] = "absent"
        else:
            rva = raw_to_rva_pe(bds_pe, raw_off)
            refs = find_adrp_add_refs(bds_pe, rva)
            assert not refs, f"BdsDxe still actively references disabled option {lbl!r} at {[hex(x) for x in refs]}"
            disabled_status[lbl] = "unreferenced"

    assert b"[M2c/5]" not in bds_pe, (
        "BdsDxe still contains debug milestone [M2c/5] log"
    )
    return {
        "bootloader_menu_refs": [f"0x{x:x}" for x in bl_refs],
        "disabled_options": disabled_status,
    }


def collect_inf_guids(dev_dir: Path) -> set[str]:
    guids = set()
    bin_dir = dev_dir / "Binaries"
    if not bin_dir.is_dir():
        return guids
    for inf in bin_dir.rglob("*.inf"):
        txt = inf.read_text(encoding="utf-8", errors="ignore")
        m = re.search(r"FILE_GUID\s*=\s*([0-9A-Fa-f-]+)", txt)
        if m:
            guids.add(str(uuid.UUID(m.group(1))))
    return guids


def resolve_device_dirs(cfg: dict) -> tuple[Path, Path]:
    overlay_dir = ROOT / "src_overlay" / "Platforms" / cfg["package"] / "Device" / cfg["device"]
    ext_name = (cfg.get("verify") or {}).get("local_extracted_dir") or ""
    if ext_name:
        ext_dir = ROOT / ext_name
        if ext_dir.exists():
            return overlay_dir, ext_dir
    return overlay_dir, overlay_dir


def verify_universal_core(
    img_path: Path,
    cfg: dict,
    pei_pe: bytes,
    fb_pe: bytes,
    ram_pe: bytes,
    smbios_pe: bytes,
    ll_pe: bytes,
    cpudxe_pe: bytes,
    dxe_pe: bytes,
) -> None:
    vcfg = cfg["verify"]
    sec_tok = (vcfg.get("sec_finder_token") or "PakalaSecFinder").encode("ascii")
    stage_token = ROOT / "emergencyunlockplz"
    assert stage_token.is_file(), "Missing AOSP fastboot stage token helper file"
    assert stage_token.read_bytes() == b"emergencyunlockplz", (
        "emergencyunlockplz must contain exactly 18 ASCII bytes without a trailing newline"
    )

    assert sec_tok in pei_pe, f"{img_path.name}: PeiUniCore missing {sec_tok!r}"
    assert b"Scheduler Protocol Address not found (variant 1)" not in pei_pe, (
        f"{img_path.name}: PeiUniCore still contains upstream broken SecProtocolFinderLib"
    )
    assert b"Display Reserved" in pei_pe and b"Project Mu on Surface Duo" in pei_pe, (
        f"{img_path.name}: PeiUniCore missing FrameBufferSerialPortLib (USE_SCREEN_FOR_SERIAL_OUTPUT=1)"
    )
    for req_label in (b"UEFI Stack\x00", b"DXE Heap\x00", b"UEFI FD\x00", b"Display Reserved\x00"):
        assert req_label in pei_pe, (
            f"{img_path.name}: PeiUniCore missing mandatory PrePi memory map label {req_label!r}"
        )
    assert not has_le_u32(pei_pe, 0xE3414000), (
        f"{img_path.name}: PeiUniCore still contains upstream colliding FV2 address 0xE3414000"
    )
    assert b"UEFI RESV" in pei_pe, (
        f"{img_path.name}: PeiUniCore missing UEFI RESV ring-buffer logger"
    )
    assert b"PrePi: ABL FDT handoff" in pei_pe, (
        f"{img_path.name}: PeiUniCore missing ABL FDT handoff log string"
    )
    abl_hob_guid_bytes = uuid.UUID("6f8e2c41-9b3a-4d7e-a51c-824f913b70e4").bytes_le
    assert abl_hob_guid_bytes in pei_pe, (
        f"{img_path.name}: PeiUniCore missing gPablAblFdtHobGuid"
    )
    assert has_le_u32(pei_pe, 0x444C534D) or has_arm64_movz_imm16(pei_pe, 0x534D), (
        f"{img_path.name}: PeiUniCore missing LIVE_RING seal magic 'MSLD'"
    )

    assert b"Skipping low RAM entry" in ram_pe, (
        f"{img_path.name}: RamPartitionDxe missing underflow fix"
    )
    assert has_arm64_dc_cvac(fb_pe), (
        f"{img_path.name}: SimpleFbDxe missing dc cvac (WriteBackDataCacheRange)"
    )

    exp_res = vcfg.get("expected_resolution") or []
    if len(exp_res) == 2:
        w, h = int(exp_res[0]), int(exp_res[1])
        w_ok = has_arm64_movz_imm16(fb_pe, w) or has_le_u32(fb_pe, w)
        h_ok = has_arm64_movz_imm16(fb_pe, h) or has_le_u32(fb_pe, h)
        assert w_ok and h_ok, f"{img_path.name}: SimpleFbDxe does not encode {w}x{h}"

    for tok in vcfg.get("smbios_tokens") or []:
        assert tok.encode("ascii") in smbios_pe, (
            f"{img_path.name}: SmBiosTableDxe missing token {tok!r}"
        )

    for s in [
        b"[EXC] Recursive exception suppressed",
        b"[EXC] Holding 5s before warm reset",
    ]:
        assert s in cpudxe_pe, (
            f"{img_path.name}: ArmCpuDxe missing hardened exception handler symbol {s!r}"
        )
        assert s in dxe_pe, (
            f"{img_path.name}: DxeCore missing hardened exception handler symbol {s!r}"
        )
    assert b"Recursive exception occurred while dumping the CPU state" not in cpudxe_pe, (
        f"{img_path.name}: ArmCpuDxe still contains legacy MemoryProtectionExceptionHandler string"
    )

    wdog_guard = bool((cfg.get("oem_profile") or {}).get("boot_hw_wdog_guard", False))
    if wdog_guard:
        assert b"PrePi: HW WDOG guard armed" in pei_pe, (
            f"{img_path.name}: PeiUniCore missing PrePi HW WDOG guard arm message"
        )
    else:
        assert b"PrePi: HW WDOG guard armed" not in pei_pe, (
            f"{img_path.name}: PeiUniCore unexpectedly compiled PrePi HW WDOG guard arming"
        )
    assert uuid.UUID("27abf055-b1b8-4c26-8048-748f37baa2df").bytes_le in ram_pe, (
        f"{img_path.name}: RamPartitionDxe missing gEfiEventExitBootServicesGuid safety disarm"
    )

    assert b"UEFI RESV" in ll_pe, (
        f"{img_path.name}: LinuxLoader missing BaseDebugLibSerialPort / UEFI RESV logger"
    )
    assert b"[M3/5]" not in ll_pe and b"[M4/5]" not in ll_pe and b"[M5b/5]" not in ll_pe, (
        f"{img_path.name}: LinuxLoader still contains debug milestone wait banners"
    )
    assert b"\v[Fastboot] Log output confined to bottom 1/3" in ll_pe, (
        f"{img_path.name}: LinuxLoader missing bottom 1/3 Fastboot log window banner"
    )

    expected_vidpid = struct.pack("<HH", 0x18D1, 0xD00D)
    old_vidpid = struct.pack("<HH", 0x045E, 0x0C2F)
    assert ll_pe.count(expected_vidpid) >= 2, (
        f"{img_path.name}: LinuxLoader missing expected Fastboot USB VID/PID 18D1:D00D (HS+SS)"
    )
    assert old_vidpid not in ll_pe, (
        f"{img_path.name}: LinuxLoader still contains old Surface Duo USB VID/PID 045E:0C2F"
    )

    assert (
        (has_arm64_movz_imm16(ll_pe, 0x96E3) or has_le_u32(ll_pe, 0x004796E3))
        and (has_arm64_movz_imm16(ll_pe, 0x77C7) or has_le_u32(ll_pe, 0x009177C7))
        and (has_arm64_movz_imm16(ll_pe, 0x6BFE) or has_le_u32(ll_pe, 0x004D6BFE))
    ), (
        f"{img_path.name}: LinuxLoader missing Gemini (#4796E3 -> #9177C7) or DeepSeek (#4D6BFE) RGB span colors"
    )
    assert has_arm64_lt_30000(ll_pe), (
        f"{img_path.name}: LinuxLoader missing 30000ms Fastboot battery refresh interval"
    )

    banner_model = vcfg.get("banner_model") or ""
    abl_product = vcfg.get("abl_product") or ""
    i18n_path = ROOT / "src_overlay/Platforms/QcomModulePkg/Resources/pabl_i18n.json"
    i18n_data = json.loads(i18n_path.read_text(encoding="utf-8"))

    def display_cols(text: str) -> int:
        return sum(1 if ord(ch) < 0x80 else 2 for ch in text if ch not in ("\r", "\n"))

    menu_labels = [
        "START",
        "Reboot >",
        "RPMB Operations >",
        "Toggle Primary Boot OS",
        "Language: EN / 中文",
        "Reboot > PABL-FB",
        "Reboot > Bootloader",
        "Reboot > Recovery",
        "Reboot > FastbootD",
        "Reboot > Android",
        "Reboot > ESP",
        "Reboot > EDL",
        "Reboot > Power Off",
        "Reboot > Back",
        "RPMB > Reset Rollback",
        "RPMB > Toggle Region",
        "RPMB > OEM Unlock: Off",
        "RPMB > OEM Unlock: On",
        "RPMB > Unlock BL",
        "RPMB > Lock BL",
        "RPMB > Unlock Critical",
        "RPMB > Lock Critical",
        "RPMB > Back",
    ]
    exp_res = vcfg.get("expected_resolution") or []
    max_chars_big = 22
    if len(exp_res) == 2:
        res_w, res_h = int(exp_res[0]), int(exp_res[1])
        is_hor = res_w >= res_h
        num_per_row = 80 if is_hor else 45
        max_row_target = 25 if is_hor else 33
        sf1 = (res_w // 8) // num_per_row
        sf2 = (res_h // 19) // max_row_target
        sf = min(sf1, sf2)
        if sf < 2:
            sf = 1
        elif sf > 4:
            sf = 4
        max_chars_big = (res_w // 8) // (sf * 2)
    for lbl in menu_labels:
        cols = display_cols(lbl)
        assert cols <= 22, (
            f"{img_path.name}: menu label {lbl!r} ({cols} cols) exceeds tightest portrait 1-line bound (22)"
        )
        assert cols <= max_chars_big, (
            f"{img_path.name}: menu label {lbl!r} ({cols} cols) exceeds {exp_res} BIG_FACTOR 1-line bound ({max_chars_big})"
        )
    for key, entry in i18n_data.items():
        if "max_cols" in entry:
            for lang in ("en", "zh"):
                cols = display_cols(entry[lang])
                assert cols <= 22 and cols <= max_chars_big, (
                    f"{img_path.name}: i18n {key}.{lang} ({cols} cols) exceeds 1-line bound ({min(22, max_chars_big)})"
                )

    core_ll_strings = [
        b"START\x00",
        b"Reboot >\x00",
        b"RPMB Operations >\x00",
        b"Toggle Primary Boot OS\x00",
        "Language: EN / 中文".encode("utf-8") + b"\x00",
        "语言: 中文 / EN".encode("utf-8") + b"\x00",
        "启动系统".encode("utf-8") + b"\x00",
        "重启选项 >".encode("utf-8") + b"\x00",
        "RPMB 操作 >".encode("utf-8") + b"\x00",
        "切换默认启动系统".encode("utf-8") + b"\x00",
        "RPMB > 清除防回滚".encode("utf-8") + b"\x00",
        "RPMB > 切换区域锁".encode("utf-8") + b"\x00",
        "设备信息".encode("utf-8") + b"\x00",
        "电池电压 - %u mV (最低阈值: %u mV, %a)".encode("utf-8") + b"\x00",
        "发现 PABL-FB 新版本: %a (#%u)".encode("utf-8") + b"\x00",
        "确认清除防回滚索引".encode("utf-8") + b"\x00",
        "确认切换区域至 %a".encode("utf-8") + b"\x00",
        "确认解锁 Bootloader".encode("utf-8") + b"\x00",
        "按电源键暂停启动\n\n\n\n".encode("utf-8") + b"\x00",
        b"Reboot > PABL-FB\x00",
        b"Reboot > Bootloader\x00",
        b"Reboot > Recovery\x00",
        b"Reboot > FastbootD\x00",
        b"Reboot > Android\x00",
        b"Reboot > ESP\x00",
        b"Reboot > EDL\x00",
        b"Reboot > Power Off\x00",
        b"Reboot > Back\x00",
        b"RPMB > Reset Rollback\x00",
        b"RPMB > OEM Unlock: Off\x00",
        b"RPMB > OEM Unlock: On\x00",
        b"RPMB > Unlock BL\x00",
        b"RPMB > Lock BL\x00",
        b"RPMB > Unlock Critical\x00",
        b"RPMB > Lock Critical\x00",
        b"RPMB > Back\x00",
        b"DO NOT RESET ROLLBACK INDEX\x00",
        b"RESET ROLLBACK INDEX\x00",
        b"[Fastboot] RPMB operation cancelled\n",
        b"[Fastboot] %a operation cancelled\n",
        b"Android (Trailing Boot)",
        b"oem reboot-post-abl",
        b"oem reboot-edl\x00",
        b"oem boot-android\x00",
        b"Rebooting the device into EDL mode",
        b"PM_PON_SOFT_SPARE(0x7148)",
        b"Post-ABL misc cfg CRC mismatch",
        b"LinuxLoader: Post-ABL Fastboot one-shot flag detected",
        b"LinuxLoader: Post-ABL one-shot target detected (%u)",
        b"One-shot BootFromEsp returned: %r, entering Fastboot...",
        b"One-shot BootFromTrailingKernel returned: %r, entering Fastboot...",
        b"RebootToRecoveryCold: WriteRecoveryMessage failed: %r",
        b"RebootToFastbootD: WriteRecoveryMessage failed: %r",
        b"RebootToAndroid: failed to write misc flag: %r",
        b"RebootToEsp: failed to write misc flag: %r",
        "EDL".encode("utf-16le") + b"\x00\x00",
        "\\EFI\\BOOT\\BOOTAA64.EFI".encode("utf-16le"),
        b"Error Reading the secure state",
        b"VBRwDevice failed with",
        "devinfo".encode("utf-16le"),
        b"devinfo-source\x00",
        b"Battery Voltage - %u mV (Critical: %u mV, %a)\x00",
        b"LOW, use EDL or leave Stock Fastboot/PABL-FB mode immediately\x00",
        b"Battery Voltage - unavailable\x00",
        b"Warning: unable to read charger flash status (%r), bypassing check\n",
        b"Trailing Boot - present (%a), OEM Key: match (%a)\x00",
        b"Trailing Boot - present (%a), OEM Key: mismatch (%a)\x00",
        b"Trailing Boot - present (%a), OEM Key: no-avb (%a)\x00",
        b"Trailing Boot - absent, OEM Key: ready (%a)\x00",
        b"Trailing Boot - corrupt, OEM Key: ready (%a)\x00",
        b"PABL-FB Version - %a\x00",
        b"Post-ABL Fastboot (PABL-FB) for %a by WASDDestroy (with Gemini 4 Series and DeepSeek v4.1 Flash)",
        b"\nVolume up/down to browse menu, Power to select\n\n",
        b"Gemini\x00",
        b"DeepSeek\x00",
        b"is-userspace\x00",
        b"MarkCurrentSlotSuccessful: Slot %s attr 0x%lx -> 0x%lx",
        b"Error writing primary GPT header",
        b"Failed to load/authenticate boot image: %r",
        b"fetch:\x00",
        b"max-fetch-size\x00",
        b"Flashing is not allowed for Critical Partitions\n\x00",
        b"Erase is not allowed for Critical Partitions\n\x00",
        b"misc cleared; Post-ABL persistent config reset and reloaded\x00",
        b"misc flashed; Post-ABL persistent config reloaded\x00",
        "shrm".encode("utf-16le") + b"\x00\x00",
        "cpucp".encode("utf-16le") + b"\x00\x00",
        "storsec".encode("utf-16le") + b"\x00\x00",
        "pvmfw".encode("utf-16le") + b"\x00\x00",
        "persist".encode("utf-16le") + b"\x00\x00",
        "modemst".encode("utf-16le") + b"\x00\x00",
        "fsg".encode("utf-16le") + b"\x00\x00",
        "mibib".encode("utf-16le") + b"\x00\x00",
        b"oem allow-rpmb-operations\x00",
        b"oem unlock-go\x00",
        b"oem rpmb-info\x00",
        b"oem clearindex\x00",
        b"oem toggle-log-display\x00",
        b"log-display\x00",
        b"Usage: fastboot oem toggle-log-display <0|1>\x00",
        b"log-display: 1 (persistent)\x00",
        b"log-display: 0 (persistent)\x00",
        b"Failed to persist log-display setting to misc\x00",
        b"oem record-early-klog\x00",
        b"record-early-klog\x00",
        b"Usage: fastboot oem record-early-klog <0|1>\x00",
        b"record-early-klog: 1 (persistent)\x00",
        b"record-early-klog: 0 (persistent)\x00",
        b"Failed to persist record-early-klog setting to misc\x00",
        b"oem set-primary-boot\x00",
        b"Usage: fastboot oem set-primary-boot <android|esp|pabl>\x00",
        b"primary-boot-os: %a (persistent)\x00",
        b"Failed to persist primary-boot-os to misc\x00",
        b"oem set-ui-lang\x00",
        b"ui-lang\x00",
        b"Usage: fastboot oem set-ui-lang <en|zh>\x00",
        b"ui-lang: %a (persistent)\x00",
        b"Failed to persist ui-lang to misc\x00",
        b"/soc/qcom_ramoops\x00",
        b"Flash %s success\x00",
        "_ab".encode("utf-16le"),
        b"oem verify-oem-rot\x00",
        b"oem-rot-status\x00",
        b"oem-rot-source\x00",
        b"oem-rot-pk-len\x00",
        b"oem-rot-pk-sha256\x00",
        b"oem-rot-digest-sha256\x00",
        b"oem-rot-os-ver\x00",
        b"oem-rot-spl\x00",
        b"oem-rot-frs\x00",
        b"frs_devinfo: %a",
        b"OEM RoT PASS\x00",
        "vbmeta_system_a".encode("utf-16le"),
        b"ErasePartition: zeroed head=0x%lx tail=0x%lx (part=0x%lx)\n\x00",
        b"ErasePartition: head zero-wipe failed: %r\n\x00",
        b"0x%llx\x00",
        b"oem super-partition-state\x00",
        b"Usage: fastboot oem super-partition-state [all]\x00",
        b"Super partition unhealthy\x00",
        b"super partition healthy\x00",
        b"oem wdog-test\x00",
        b"Usage: fastboot oem wdog-test [status|probe|bite [ms]]\x00",
        b"wdog probe PASS\x00",
        b"wdog bite armed\x00",
        b"wdog-bite\x00",
        b"oem boot-wdog\x00",
        b"boot-wdog\x00",
        b"oem avb2-passthrough\x00",
        b"oem noavb-orange\x00",
        b"avb2-passthrough\x00",
        b"noavb-orange\x00",
        b"vb-mode\x00",
        b"AVB2 Passthrough: loaded",
        b"ShutdownUefiBootServices: HW WDOG guard disarmed",
        b"LinuxLoader: HW WDOG guard disarmed for Fastboot UI",
        b"BootFromEsp: HW WDOG guard disarmed",
        b"NOTE: fetching logical partition is experimental\x00",
        b"WARNING: logical %a unhealthy (%a, fs=%a, m0=0x%x, m400=0x%x)\x00",
        b"WARNING: logical %a unhealthy (%a, fs=%a)\x00",
        b"WARNING: super state unhealthy (%a)\x00",
        b"Super Partition - UNHEALTHY (%a)\x00",
        b"Super Partition - healthy (%a, %u parts)\x00",
        "logfs".encode("utf-16le"),
        "FASTBOOT".encode("utf-16le"),
        "INDEX.TXT".encode("utf-16le"),
        "FBLOG%u.TXT".encode("utf-16le"),
        b"=== PABL-FB MU_RING_LOG",
        b"init_boot\x00",
        "init_boot".encode("utf-16le"),
        b"Failed to load Bootconfig",
        b"DTBO size is too big: 0x%x\n",
        b"ramoops.mem_address=0x%llx",
        b"pabl_ramoops@%llx",
        "KERNEL".encode("utf-16le"),
        "KLOG%u.TXT".encode("utf-16le"),
        "KPANIC.TXT".encode("utf-16le"),
        "PREVLOG.TXT".encode("utf-16le"),
        b"cmd-boot-start",
        b"exit-bs",
        b"GPT entry not found on Lun:%d for partition %s, skipping\n",
        b"Error in GPT header, GUID is not match for %s!\n",
        b"update partition table (erase LUN data)\n",
        b"update partition GPT (don't erase LUN data)\n",
        b"Skipping LUN erase before GPT update\n",
        "partition-erase".encode("utf-16le"),
        b"PatchGpt: backup=0x%lx entries=0x%lx last=0x%lx trail=%u extend=%u\n",
        b"PatchGpt: entry %u [%lu..%lu] overlaps entry %u [%lu..%lu]\n",
        b"GPT: Primary and backup header geometry mismatch\n",
        b"Single-sided GPT requires unlock_critical",
        b"PABL-FB: primary-only GPT; synthesizing backup GPT",
        b"PABL-FB: backup-only GPT; synthesizing primary GPT",
        b"GPT primary entry array CRC mismatch",
        b"GPT backup entry array CRC mismatch",
        b"GPT primary/backup entries mismatch",
        b"WriteGpt: Phase 1 backup GPT flushed",
        b"QueryKernelMemoryRegion: using PlatformMemoryMap Kernel",
        b"StockABL: FDT=",
        b"BootLinux: using StockABL cmdline",
        b"BootLinux: using StockABL bootconfig",
        b"GetSocDtb: selected DtbIdx=",
        b"GetBoardDtb: selected DtboIdx=",
        b"trailing-boot\x00",
        b"primary-boot-os\x00",
        b"has-slot:kernel_boot\x00",
        b"partition-type:kernel_boot_a\x00",
        b"has-slot:pabl_fb\x00",
        b"partition-type:pabl_fb_a\x00",
        b"has-slot:raw_boot\x00",
        b"partition-type:raw_boot_a\x00",
        b"Trailing non-zero data at 0x%lx after payload (0x%lx)\x00",
        b"TrailingBoot meta CRC mismatch",
        b"Flashed %s @ 0x%lx (%lu B)",
        b"Kept compact AVB meta (%lu B) for KeyMint",
        b"Flashed PABL-FB to %s (%lu B)",
        b"Trailing kernel preserved (%lu B)",
        b"UEFI/PABL-FB image detected; use 'flash pabl_fb'",
        b"Redirected %s -> trailing kernel (PABL-FB kept)",
        b"Redirected erase %s -> trailing (PABL-FB kept)",
        b"Erased trailing kernel on %s",
        b"Refusing to erase pabl_fb; use 'erase raw_boot'",
        b"Flashed raw %s (%lu B)",
        b"Erased raw %s",
        b"%s lacks PABL-FB; flash pabl_fb or raw_boot",
        b"oem boot-recovery",
        b"detected Recovery boot from StockABL handoff",
        b"boot-linux-exit",
        b"fastboot-init",
        b"pending OTA verification (Successful=0",
        b"androidboot.pabl_fb.ver_code=",
        b"androidboot.pabl_fb.ver_name=",
        b"pabl-fb-version",
        b"pabl-fb-version-code",
        b"PABL-FB update available:",
        b"BootUpdateHint:",
        b"PABL-FB Executing - Press Power + Vol- to force reset if the screen freezes for 30s+\x00",
        "PABL-FB 正在运行 - 若卡屏超过 30 秒，请长按电源键 + 音量减强制重启".encode("utf-8") + b"\x00",
        b"BootExecutingBanner:",
        b"Avoid flashing between 00:00 and 06:00!",
        b"LinuxLoader: first-boot license terms not yet accepted; showing prompt\n",
        b"LinuxLoader: license terms declined; entering stock-restore-only Fastboot\n",
        b"terms-status\x00",
        b"stock-restore-targets\x00",
        b"oem poweroff\x00",
        b"Terms declined: stock restore mode only\x00",
        b"Terms declined: target not in stock restore list\x00",
        b"Stock restore mode: unlock_critical bypassed\x00",
        b"Meta image not allowed in stock restore mode\x00",
        b"\nLicense Not Accepted - Stock Restore Mode\n\x00",
        "\n未同意许可条款 - 仅限恢复原厂模式\n".encode("utf-8") + b"\x00",
        b"Agree and continue (wait %us)\x00",
        "同意条款并继续 (请等待 %u 秒)".encode("utf-8") + b"\x00",
    ]
    supports_no_avb = bool(cfg["oem_profile"].get("supports_no_avb", True))
    if supports_no_avb:
        core_ll_strings.extend([
            b"[Fastboot] Cleared RPMB rollback indices: 0..31 (no reboot)\n",
            b"[Fastboot] FRP OEM Unlock Switch: 0x%02x (%a)\n",
            b"[Fastboot] Flashing Unlock is not allowed (FRP=%u, status=%r)\n",
            b"allow-rpmb-operations\x00",
            b"allow-rpmb-operations: 1 (volatile)\x00",
            b"emergencyunlockplz\x00",
            b"Usage: fastboot oem unlock-go\x00",
            b"Device already unlocked\x00",
            b"Stage emergencyunlockplz first\x00",
            b"Failed to persist FRP allow-unlock: %r\x00",
            b"Usage: fastboot oem rpmb-info [all]\x00",
            b"devinfo_source: %a\x00",
            b"rollback_index[4..31]: all 0\x00",
            b"rollback_index: unavailable (source!=rpmb)\x00",
            b"rollback-index:\x00",
            b"RPMB operations disabled, enable allow-rpmb-operations first\x00",
            b"Cleared rollback indices: 0..31\x00",
            b"NoAVB KeyMint: PkSha256=%a\n\x00",
            b"NoAVB KeyMint: RotSha256=%a\n\x00",
            b"NoAVB KeyMint: KeyMasterGetFRSAndUDS -> %r\n",
            b"NoAVB KeyMint: VBSendMilestone -> %r\n",
            b"KeyMasterGetFRSAndUDS: Get FRSAndUDS err",
            b"AVB2 boot blocked: AVB2 Passthrough is OFF",
            b"androidboot.verifiedbootstate=green\x00",
            b"androidboot.verifiedbootstate=orange\x00",
            b"androidboot.vbmeta.device_state=locked",
            b"androidboot.vbmeta.digest=",
            b"pabl.erofs\x00",
            b"init.pabl\x00",
            b"/data/s2\x00",
            b"pabl-init: bound /vendor/etc/fstab.qcom",
            b"ShouldStripFirstStageAvb: %s exists but vbmeta_a absent (StockABL NO_AVB)",
        ])
    else:
        core_ll_strings.extend([
            b"NO_AVB unsupported on this device\x00",
            b"RPMB operations unsupported on non-NO_AVB device\x00",
            b"RPMB rollback reset unsupported on non-NO_AVB device\x00",
            b"RPMB info unsupported on non-NO_AVB device\x00",
            b"RPMB unlock unsupported on non-NO_AVB device\x00",
            b"RPMB lock unsupported on non-NO_AVB device\x00",
            b"RPMB critical unlock unsupported on non-NO_AVB device\x00",
            b"RPMB critical lock unsupported on non-NO_AVB device\x00",
        ])
        for rpmb_dead in (
            b"[Fastboot] Cleared RPMB rollback indices: 0..31 (no reboot)\n",
            b"Cleared rollback indices: 0..31\x00",
            b"rollback-index:\x00",
        ):
            assert rpmb_dead not in ll_pe, (
                f"{img_path.name}: non-NO_AVB LinuxLoader unexpectedly compiled RPMB string {rpmb_dead!r}"
            )

    overlay_dir, _ = resolve_device_dirs(cfg)
    expected_super_csv = "odm,product,system,system_ext,system_dlkm,vendor,vendor_dlkm"
    pcd_inc = overlay_dir / "PcdsFixedAtBuild.dsc.inc"
    if pcd_inc.is_file():
        m_sup = re.search(
            r'PcdPablSuperRequiredPartitions\s*\|\s*"([^"]+)"',
            pcd_inc.read_text(encoding="utf-8", errors="ignore"),
        )
        if m_sup:
            expected_super_csv = m_sup.group(1)
    core_ll_strings.append(expected_super_csv.encode("ascii") + b"\x00")
    expected_restore_csv = "raw_boot,abl,xbl,partition:4"
    if pcd_inc.is_file():
        m_rst = re.search(
            r'PcdPablDeclinedRestoreTargets\s*\|\s*"([^"]+)"',
            pcd_inc.read_text(encoding="utf-8", errors="ignore"),
        )
        if m_rst:
            expected_restore_csv = m_rst.group(1)
    core_ll_strings.append(expected_restore_csv.encode("ascii") + b"\x00")
    if banner_model:
        core_ll_strings.append(banner_model.encode("ascii") + b"\x00")
    if abl_product:
        core_ll_strings.append(b"\x00" + abl_product.encode("ascii") + b"\x00")

    for s in core_ll_strings:
        assert s in ll_pe, f"{img_path.name}: LinuxLoader missing Core string {s!r}"

    for u16_s in ["kernel_boot", "pabl_fb", "raw_boot", "_ab", "vbmeta_a"]:
        assert u16_s.encode("utf-16le") in ll_pe, (
            f"{img_path.name}: LinuxLoader missing UTF-16LE trailing target {u16_s!r}"
        )

    for legacy_s in [
        b"Press Volume Up or Down button to change selection",
        b"Press Power button to select",
        b"Baseband Version - %a\x00",
        b"Serial Number - %a\x00",
        b"rollback-index:%u\x00",
        b"RPMB Region Info - %a\x00",
        b"Oemowninfo Region Info - %a\x00",
        b"\x00gsn\x00",
        b"\x00Andromeda\x00",
        b" 0x%llx\x00",
        b"Error in GPT header, GUID is not match!\n",
        b"oem allow-dangerous-commands\x00",
        b"allow-dangerous-commands\x00",
        b"Fetch is not allowed in Lock State\x00",
        b"Fastboot boot command is not available in locked device",
        b"ramoops.mem_address=0xf3000000",
        b"pakala_ramoops@f3000000",
        b"tb522fastboot",
        b"boot-trailing-auth",
        b"boot-linux-addr",
        b"boot-linux-dt",
        b"boot-linux-pre-ebs",
        b"Reboot to Post-ABL Fastboot",
        b"Boot to ESP\x00",
        b"Boot to Android\x00",
        b"Restart PABL\x00",
        b"Reboot to ABL\x00",
        b"Reboot to EDL\x00",
        b"Boot to Alternate Slot\x00",
    ]:
        assert legacy_s not in ll_pe, (
            f"{img_path.name}: LinuxLoader still contains legacy/hardcoded string {legacy_s!r}"
        )

    assert (b"metadata\x00" + b"\x00" * 27 + b"partition-size:") not in ll_pe, (
        f"{img_path.name}: LinuxLoader part_info[] still hardcodes metadata (should report raw)"
    )
    for p_entry in [
        b"system\x00" + b"\x00" * 29 + b"partition-size:",
        b"userdata\x00" + b"\x00" * 27 + b"partition-size:",
        b"cache\x00" + b"\x00" * 30 + b"partition-size:",
    ]:
        assert p_entry in ll_pe, (
            f"{img_path.name}: LinuxLoader part_info[] missing {p_entry[:8]!r}"
        )
    userdata_part_prefix = (
        b"userdata" + b"\x00" * 28
        + b"partition-size:" + b"\x00" * 49
        + b"partition-type:" + b"\x00" * 49
    )
    ud_off = ll_pe.find(userdata_part_prefix)
    assert ud_off >= 0, f"{img_path.name}: LinuxLoader missing part_info[userdata] struct"
    assert ll_pe[ud_off + 228 : ud_off + 233] == b"f2fs\x00", (
        f"{img_path.name}: LinuxLoader part_info[userdata] type_response is not f2fs"
    )

    assert uuid.UUID("fa5f306b-f47d-4ac4-a47d-882f8204ec30").bytes_le in ll_pe, (
        f"{img_path.name}: LinuxLoader missing gQcomSpmiProtocolGuid"
    )
    assert uuid.UUID("BC0330EB-3410-4951-A617-03898DBE3372").bytes_le in ll_pe, (
        f"{img_path.name}: LinuxLoader missing gEfiLogFSPartitionGuid"
    )
    assert uuid.UUID("1b596d0d-481f-cb9b-a305-34826d76c153").bytes_le in ll_pe, (
        f"{img_path.name}: LinuxLoader missing gQcomPmicRtcProtocolGuid"
    )

    assert struct.pack("<I", 0x4C424150) in ll_pe or has_arm64_movz_imm16(ll_pe, 0x4150), (
        f"{img_path.name}: LinuxLoader missing misc control magic 'PABL'"
    )
    assert has_le_u32(ll_pe, 0x55424150) or has_arm64_movz_imm16(ll_pe, 0x4150), (
        f"{img_path.name}: LinuxLoader missing update hint magic 'PABU'"
    )
    assert has_le_u32(ll_pe, 0x52424150) or has_arm64_movz_imm16(ll_pe, 0x4150), (
        f"{img_path.name}: LinuxLoader missing RTC anchor magic 'PABR'"
    )
    assert has_le_u32(ll_pe, 0x444C534D) or has_arm64_movz_imm16(ll_pe, 0x534D), (
        f"{img_path.name}: LinuxLoader missing LIVE_RING seal magic 'MSLD'"
    )
    assert struct.pack("<I", 0x54424150) in ll_pe or has_arm64_movz_imm16(ll_pe, 0x4150), (
        f"{img_path.name}: LinuxLoader missing trailing boot magic 'PABT'"
    )


def verify_oem_capabilities(img_path: Path, cfg: dict, ll_pe: bytes) -> None:
    oem = cfg["oem_profile"]
    has_owninfo = bool(oem.get("has_oemowninfo", False))
    has_rpmb_region = bool(oem.get("has_rpmb_region", False))
    has_boardid = bool(oem.get("has_boardid_dxe", False))
    has_unlock_sn = bool(oem.get("has_bl_unlock_sn", False))
    wifi_only_no_imei = bool(oem.get("wifi_only_no_imei", False))

    if has_owninfo:
        for s in [
            "oemowninfo".encode("utf-16le"),
            b"gserialno\x00",
            b"pserialno\x00",
            b"build.display.id\x00",
            b"modelname\x00",
            b"oemowninfo-region\x00",
            b"oem oemowninfo-get\x00",
            b"No arg input,please check\x00",
            b"channelid\x00",
            b" androidboot.lenovo.psn=\x00",
            b" androidboot.lenovo.gsn=\x00",
            b" androidboot.lenovo.wifiaddr=\x00",
            b" androidboot.lenovo.btaddr=\x00",
            b" androidboot.countrycode=\x00",
            b"Build Display ID - %a\x00",
            b"GSerialno - %a\x00",
            b"PSerialno - %a\x00",
            b"oemowninfo_region: %a\x00",
        ]:
            assert s in ll_pe, f"{img_path.name}: LinuxLoader missing oemowninfo symbol {s!r}"
    else:
        assert b"Serialno - %a\x00" in ll_pe, (
            f"{img_path.name}: LinuxLoader missing non-oemowninfo 'Serialno - %a' label"
        )
        for leak in [
            "oemowninfo".encode("utf-16le"),
            b"gserialno\x00",
            b"pserialno\x00",
            b"build.display.id\x00",
            b"oemowninfo-region\x00",
            b"oem oemowninfo-get\x00",
            b"androidboot.lenovo.gsn=",
        ]:
            assert leak not in ll_pe, (
                f"{img_path.name}: LinuxLoader unexpectedly leaked oemowninfo symbol {leak!r}"
            )

    if has_rpmb_region:
        for s in [
            b"deadbeef",
            b"beefdead",
            b"rpmb-region\x00",
            b"oem toggle-region\x00",
            b"RPMB region set to %a\x00",
            b"rpmb_region: %a (ver=%u)\x00",
            b"No region lock info detected in RPMB, this is abnormal!\n",
            b"RPMB > Toggle Region\x00",
            b"DO NOT TOGGLE RPMB REGION\x00",
            b"TOGGLE REGION TO %a\x00",
            b"[Fastboot] RPMB region toggled to %a (no reboot)\n",
        ]:
            assert s in ll_pe, f"{img_path.name}: LinuxLoader missing RPMB region symbol {s!r}"
        if has_owninfo:
            for s in [
                b"RPMB/oemowninfo Region - %a/%a\x00",
                b"RPMB/oemowninfo Region - %a/%a (mismatch)\x00",
                b"RPMB/oemowninfo Region - %a/%a (invalid)\x00",
                b"RPMB/oemowninfo Region - %a/%a (abnormal)\x00",
            ]:
                assert s in ll_pe, f"{img_path.name}: LinuxLoader missing combined region symbol {s!r}"
        else:
            for s in [
                b"RPMB Region - %a\x00",
                b"RPMB Region - %a (invalid)\x00",
                b"RPMB Region - %a (abnormal)\x00",
            ]:
                assert s in ll_pe, f"{img_path.name}: LinuxLoader missing RPMB-only region symbol {s!r}"
    else:
        for leak in [
            b"deadbeef",
            b"beefdead",
            b"oem toggle-region\x00",
        ]:
            assert leak not in ll_pe, (
                f"{img_path.name}: LinuxLoader unexpectedly leaked RPMB region symbol {leak!r}"
            )

    if has_boardid:
        assert b"hwboardid\x00" in ll_pe, f"{img_path.name}: LinuxLoader missing hwboardid"
    else:
        assert b"hwboardid\x00" not in ll_pe, f"{img_path.name}: LinuxLoader leaked hwboardid"

    if has_unlock_sn:
        assert b"BL_UNLOCK_SN1\x00" in ll_pe and b"BL_UNLOCK_SN2\x00" in ll_pe, (
            f"{img_path.name}: LinuxLoader missing BL_UNLOCK_SN1/2"
        )
    else:
        assert b"BL_UNLOCK_SN1\x00" not in ll_pe and b"BL_UNLOCK_SN2\x00" not in ll_pe, (
            f"{img_path.name}: LinuxLoader leaked BL_UNLOCK_SN1/2"
        )

    if wifi_only_no_imei:
        for s in [b"imei1\x00", b"imei2\x00", b"meid\x00", b"NotSupport!\x00"]:
            assert s in ll_pe, f"{img_path.name}: LinuxLoader missing Wi-Fi IMEI token {s!r}"
    else:
        assert b"NotSupport!\x00" not in ll_pe, (
            f"{img_path.name}: LinuxLoader leaked 'NotSupport!' IMEI placeholder"
        )

    has_xiaomi_miproduct_patch = bool(oem.get("has_xiaomi_miproduct_noavb_patch", False))
    if has_xiaomi_miproduct_patch:
        for s in [
            b"InjectMiProductMountEntries\x00",
            b"OemXiaomi: patched InjectMiProductMountEntries AVB flags",
        ]:
            assert s in ll_pe, (
                f"{img_path.name}: LinuxLoader missing Xiaomi NO_AVB init patch symbol {s!r}"
            )
    else:
        assert b"OemXiaomi: patched InjectMiProductMountEntries" not in ll_pe, (
            f"{img_path.name}: LinuxLoader unexpectedly leaked Xiaomi NO_AVB init patch"
        )

    assert b"noavb-supported\x00" in ll_pe, (
        f"{img_path.name}: LinuxLoader missing 'noavb-supported' fastboot variable"
    )
    supports_no_avb = bool(oem.get("supports_no_avb", True))
    if not supports_no_avb:
        for s in [
            b"NO_AVB boot blocked: device requires AVB2 Passthrough",
            b"AVB2 Passthrough cannot be disabled (NO_AVB unsupported)",
            b"NO_AVB unsupported on this device",
        ]:
            assert s in ll_pe, (
                f"{img_path.name}: LinuxLoader missing !NO_AVB guard string {s!r}"
            )
        assert b"androidboot.verifiedbootstate=green\x00" not in ll_pe, (
            f"{img_path.name}: LinuxLoader leaked NO_AVB verifiedbootstate=green when supports_no_avb=false"
        )

    assert b"KeyPress:%u, FastbootHotkey:%u, BootReason:%u, SilentBoot:%u" in ll_pe, (
        f"{img_path.name}: LinuxLoader missing FastbootHotkey dispatch log"
    )
    fastboot_hotkey = str(oem.get("fastboot_hotkey", "vol_down"))
    if fastboot_hotkey == "vol_up_down":
        assert b"OemXiaomi: PABL fastboot hotkey = VolUp+VolDown (SCAN_ESC=0x%x)" in ll_pe, (
            f"{img_path.name}: LinuxLoader missing Xiaomi VolUp+VolDown PABL hotkey symbol"
        )
    else:
        assert b"OemXiaomi: PABL fastboot hotkey = VolUp+VolDown" not in ll_pe, (
            f"{img_path.name}: LinuxLoader unexpectedly leaked Xiaomi VolUp+VolDown PABL hotkey"
        )


def inspect_target_image(img_path: Path, cfg: dict) -> dict:
    boot = parse_bootimg(img_path)
    expected_hv = device_config.parse_int(cfg["bootimg"]["header_version"])
    assert boot["header_version"] == expected_hv, (
        f"{img_path.name}: expected v{expected_hv}, got v{boot['header_version']}"
    )

    bs_cfg = cfg["bootshim"]
    uefi_base = device_config.parse_int(bs_cfg["uefi_base"])
    uefi_size = device_config.parse_int(bs_cfg["uefi_size"])
    expected_min_payload = 0x70 + uefi_size
    if cfg["bootimg"].get("payload_mode") == "gzip_shim_fd_plus_dtb":
        assert boot["decompressed_size"] >= expected_min_payload, (
            f"{img_path.name}: payload too small {boot['decompressed_size']} < {expected_min_payload}"
        )
    else:
        assert boot["decompressed_size"] == expected_min_payload, (
            f"{img_path.name}: unexpected payload size {boot['decompressed_size']} != {expected_min_payload}"
        )

    bootshim = boot["payload"][:0x70]
    fd_bytes = boot["payload"][0x70 : 0x70 + uefi_size]
    assert len(fd_bytes) == uefi_size, f"Unexpected FD size {len(fd_bytes)}"

    bs_info = check_bootshim(bootshim, uefi_base, uefi_size)
    outer, inner, _ = extract_inner_fv(fd_bytes)

    outer_uis = {f["ui"] for f in outer["files"] if f["ui"]}
    assert "uefiplat.cfg" in outer_uis, f"{img_path.name}: uefiplat.cfg missing from outer FV"

    inner_uis = {f["ui"]: f for f in inner["files"] if f["ui"]}
    inner_by_guid = {f["guid"]: f for f in inner["files"]}
    inner_guids = set(inner_by_guid.keys())

    required_mu = [
        "SimpleFbDxe",
        "RamPartitionDxe",
        "ConPlatformDxe",
        "ConSplitterDxe",
        "GraphicsConsoleDxe",
        "PrintDxe",
        "Fat",
        "EdkShell",
        "BootMenu",
        "FrontPage",
        "LinuxLoader",
        "SmBiosTableDxe",
        "AcpiTables",
    ]
    missing_mu = [name for name in required_mu if name not in inner_uis]
    assert not missing_mu, f"{img_path.name}: missing Mu modules {missing_mu}"

    def get_pe(mod_ui: str) -> bytes:
        f = inner_uis[mod_ui]
        sec = next((s for s in f["sections"] if s["type"] in (0x10, 0x12)), None)
        assert sec is not None, f"{img_path.name}: {mod_ui} has no PE32/TE section"
        return sec["data"]

    def get_pe_by_guid(mod_guid: str) -> bytes:
        f = inner_by_guid[mod_guid]
        sec = next((s for s in f["sections"] if s["type"] in (0x10, 0x12)), None)
        assert sec is not None, f"{img_path.name}: GUID {mod_guid} has no PE32/TE section"
        return sec["data"]

    def get_pei_pe() -> bytes:
        sec_mod = next((f for f in outer["files"] if f["type"] == 3), None)
        assert sec_mod is not None, "Missing PeiUniCore SEC module in outer FV"
        sec = next((s for s in sec_mod["sections"] if s["type"] in (0x10, 0x12)), None)
        assert sec is not None, "PeiUniCore missing PE32/TE section"
        return sec["data"]

    fb_pe = get_pe("SimpleFbDxe")
    ram_pe = get_pe("RamPartitionDxe")
    smbios_pe = get_pe("SmBiosTableDxe")
    ll_pe = get_pe("LinuxLoader")
    pei_pe = get_pei_pe()
    cpudxe_pe = get_pe_by_guid("b8d9777e-d72a-451f-9bdb-bafb52a68415")
    dxe_pe = get_pe("DxeCore")

    verify_universal_core(
        img_path, cfg, pei_pe, fb_pe, ram_pe, smbios_pe, ll_pe, cpudxe_pe, dxe_pe
    )
    verify_oem_capabilities(img_path, cfg, ll_pe)

    vcfg = cfg["verify"]
    overlay_dir, dxe_ref_dir = resolve_device_dirs(cfg)
    expected_qcom = collect_inf_guids(dxe_ref_dir)
    omitted = {g.lower() for g in (vcfg.get("omitted_dxe_guids") or [])}
    expected_qcom -= omitted
    missing_qcom = sorted(expected_qcom - inner_guids)
    assert not missing_qcom, f"{img_path.name}: missing {cfg['device']} Qcom DXEs: {missing_qcom}"
    for om_guid in omitted:
        assert om_guid not in inner_guids, f"{img_path.name}: DXE ({om_guid}) should be omitted"

    for drv_name, drv_guid in (vcfg.get("required_dxe_guids") or {}).items():
        assert drv_guid.lower() in inner_guids, (
            f"{img_path.name}: missing required {drv_name} ({drv_guid})"
        )

    for raw_name in vcfg.get("required_raw_files") or []:
        assert raw_name in inner_uis, f"{img_path.name}: missing {raw_name}"

    apriori_order = vcfg.get("apriori_order") or []
    if apriori_order:
        apriori_file = inner_by_guid.get("fc510ee7-ffdc-11d4-bd41-0080c73c8881")
        assert apriori_file is not None, f"{img_path.name}: missing DXE APRIORI file"
        apriori_raw = next(
            (s["data"] for s in apriori_file["sections"] if s["type"] == 0x19),
            None,
        )
        assert apriori_raw is not None and (len(apriori_raw) % 16) == 0, (
            f"{img_path.name}: malformed DXE APRIORI raw section"
        )
        apriori_guids = [
            str(uuid.UUID(bytes_le=apriori_raw[i : i + 16])).lower()
            for i in range(0, len(apriori_raw), 16)
        ]
        prev_idx = -1
        for dep_name, dep_guid_raw in apriori_order:
            dep_guid = dep_guid_raw.lower()
            assert dep_guid in inner_by_guid, (
                f"{img_path.name}: missing {dep_name} ({dep_guid}) in FV"
            )
            assert dep_guid in apriori_guids, (
                f"{img_path.name}: missing {dep_name} ({dep_guid}) in APRIORI"
            )
            cur_idx = apriori_guids.index(dep_guid)
            assert cur_idx > prev_idx, (
                f"{img_path.name}: unexpected APRIORI order for {dep_name} (idx={cur_idx} <= {prev_idx})"
            )
            prev_idx = cur_idx

    binary_checks = {}
    for check_group in ("dxe_binary_patches", "stock_dxe_bytes"):
        binary_checks.update(vcfg.get(check_group) or {})

    for drv_name, patches in binary_checks.items():
        drv_dir = overlay_dir / "Binaries" / "QcomPkg" / "Drivers" / drv_name
        drv_inf = drv_dir / f"{drv_name}.inf"
        if not drv_inf.exists() and drv_dir.is_dir():
            drv_inf = next(drv_dir.glob("*.inf"), drv_inf)
        if not drv_inf.exists():
            ref_dir = dxe_ref_dir / "Binaries" / "QcomPkg" / "Drivers" / drv_name
            drv_inf = ref_dir / f"{drv_name}.inf"
            if not drv_inf.exists() and ref_dir.is_dir():
                drv_inf = next(ref_dir.glob("*.inf"), drv_inf)
        inf_txt = drv_inf.read_text(encoding="utf-8")
        m_guid = re.search(r"FILE_GUID\s*=\s*([0-9A-Fa-f-]+)", inf_txt)
        assert m_guid is not None, f"Cannot find {drv_name} FILE_GUID"
        drv_pe = get_pe_by_guid(str(uuid.UUID(m_guid.group(1))))
        for off_val, patch_hex in patches:
            off = device_config.parse_int(off_val)
            exp = bytes.fromhex(patch_hex)
            got = drv_pe[off : off + len(exp)]
            assert got == exp, (
                f"{img_path.name}: {drv_name}.efi binary byte mismatch @ 0x{off:x}: "
                f"got {got.hex()}, expected {patch_hex}"
            )

    bds_boot_order = None
    if vcfg.get("check_bds_linuxloader_only", False):
        bds_pe = get_pe("BdsDxe")
        bds_boot_order = verify_bds_linuxloader_only(bds_pe)
        assert b"[M1/5]" not in bds_pe and b"[M2b/5]" not in bds_pe, (
            f"{img_path.name}: BdsDxe still contains debug milestone wait banners"
        )

    dload_cookie = vcfg.get("dload_cookie_addr")
    if dload_cookie:
        cookie_val = device_config.parse_int(dload_cookie)
        assert b"DloadCookieAddr" in pei_pe and struct.pack("<I", cookie_val) in pei_pe, (
            f"{img_path.name}: PeiUniCore missing DloadCookieAddr=0x{cookie_val:08X} in PlatformConfigurationMap"
        )

    mem_checks = {}
    for region in vcfg.get("memory_map_checks") or []:
        r_name = region["name"]
        r_addr = device_config.parse_int(region["addr"])
        r_len = device_config.parse_int(region["length"])
        mem_checks[r_name] = check_mem_pair(pei_pe, r_addr, r_len) and (r_name.encode("ascii") in pei_pe)
    assert all(mem_checks.values()), (
        f"{img_path.name}: {cfg['device']} memory map mismatch {mem_checks}"
    )

    return {
        "file": str(img_path),
        "total_size": boot["total_size"],
        "sha256": boot["sha256"],
        "header_version": boot["header_version"],
        "os_version_raw": boot["os_version_raw"],
        "kernel_size": boot["kernel_size"],
        "fd_sha256": sha256_bytes(fd_bytes),
        "bootshim": bs_info,
        "outer_ffs_count": outer["file_count"],
        "inner_ffs_count": inner["file_count"],
        "qcom_dxe_count": len(expected_qcom),
        "bds_boot_order": bds_boot_order,
        "mem_checks": mem_checks,
        "status": "PASS",
    }


def verify_tb522_sec_protocol_finder() -> dict:
    """Verify exact 40-byte TE RVA protocol resolution against TB522 stock uefi_a.img."""
    uefi_a = (
        ROOT
        / "TB522_Readback_+2"
        / "GeekFlashTool_Readback_20261211211239100"
        / "uefi_a.img"
    )
    if not uefi_a.exists():
        return {"status": "SKIPPED (local uefi_a.img readback not present)"}
    data = uefi_a.read_bytes()
    fv0_off = data.find(b"_FVH") - 0x28
    fv = data[fv0_off : fv0_off + 0x400000]
    te_off = 0x1000
    while struct.unpack_from("<I", fv, te_off)[0] != 0xAA645A56:
        te_off += 4
    assert 0xA7000000 + te_off == 0xA7001F38, f"Unexpected TE offset 0x{te_off:x}"

    file_size = struct.unpack_from("<I", fv, te_off - 4)[0] & 0xFFFFFF
    te = fv[te_off : te_off + file_size]
    nsec = te[4]
    stripped = struct.unpack_from("<H", te, 6)[0]
    img_base = struct.unpack_from("<Q", te, 16)[0]
    te_hdr_sz = 40

    def te_to_va(off: int) -> int:
        return img_base + off + stripped - te_hdr_sz

    def decode_adrp(insn: int, pc_va: int):
        if (insn & 0x9F000000) != 0x90000000:
            return None
        rd = insn & 0x1F
        if rd == 31:
            return None
        imm21 = (((insn >> 5) & 0x7FFFF) << 2) | ((insn >> 29) & 3)
        if imm21 & (1 << 20):
            imm21 -= 1 << 21
        return rd, (pc_va & ~0xFFF) + (imm21 << 12)

    def decode_add64(insn: int):
        if (insn & 0xFF800000) != 0x91000000:
            return None
        rd, rn = insn & 0x1F, (insn >> 5) & 0x1F
        if rd == 31 or rn == 31:
            return None
        imm12 = ((insn >> 10) & 0xFFF) << (12 if ((insn >> 22) & 1) else 0)
        return rd, rn, imm12

    def is_term(insn: int) -> bool:
        return (
            insn == 0xD65F03C0
            or (insn & 0xFC000000) in (0x94000000, 0x14000000)
        )

    def find_proto(guid_str: str) -> int:
        gbytes = uuid.UUID(guid_str).bytes_le
        guid_off = te.find(gbytes)
        assert guid_off >= 0 and guid_off % 4 == 0
        te_va_start = te_to_va(0)
        te_va_end = te_to_va(file_size)
        guid_va = te_to_va(guid_off)
        code_start = (te_hdr_sz + nsec * 40 + 3) & ~3
        fallback = 0
        for off in range(code_start, file_size - 8, 4):
            a = decode_adrp(struct.unpack_from("<I", te, off)[0], te_to_va(off))
            if not a:
                continue
            rd1, page1 = a
            guid_add_off = 0
            for d in range(4, 24, 4):
                if off + d + 4 > file_size:
                    break
                i2 = struct.unpack_from("<I", te, off + d)[0]
                if is_term(i2):
                    break
                ad = decode_add64(i2)
                if ad and ad[0] == rd1 and ad[1] == rd1:
                    if page1 + ad[2] == guid_va:
                        guid_add_off = off + d
                    break
            if not guid_add_off:
                continue
            ws = max(code_start, off - 28)
            we = min(file_size - 4, guid_add_off + 24)
            cur = off
            while cur > ws:
                cur -= 4
                if is_term(struct.unpack_from("<I", te, cur)[0]):
                    ws = cur + 4
                    break
            for cur in range(guid_add_off + 4, we, 4):
                if is_term(struct.unpack_from("<I", te, cur)[0]):
                    we = cur
                    break
            for cur in range(ws, we - 7, 4):
                pa = decode_adrp(struct.unpack_from("<I", te, cur)[0], te_to_va(cur))
                if not pa or pa[0] == rd1:
                    continue
                prd1, ppage1 = pa
                for dp in range(4, 24, 4):
                    if cur + dp > we:
                        break
                    pi2 = struct.unpack_from("<I", te, cur + dp)[0]
                    if is_term(pi2):
                        break
                    pad = decode_add64(pi2)
                    if pad and pad[0] == prd1 and pad[1] == prd1:
                        cand_va = ppage1 + pad[2]
                        if te_va_start < cand_va < te_va_end and cand_va != guid_va:
                            cand_off = cand_va - te_va_start
                            cand_phys = 0xA7000000 + te_off + cand_off
                            if (cand_phys & 7) == 0:
                                head = struct.unpack_from("<Q", te, cand_off)[0]
                                if (head & 0xFFFF0000) == 0x00010000:
                                    return cand_phys
                            if fallback == 0:
                                fallback = cand_phys
                        break
        return fallback

    sched_phys = find_proto("8ec2bd8d-56d7-49ef-8796-631778f8ebf8")
    dtb_phys = find_proto("3a06e1e8-61f6-11eb-bbed-4b476e2ff6a7")
    assert sched_phys == 0xA703CE48, f"Expected SchedIntf 0xA703CE48, got 0x{sched_phys:x}"
    assert dtb_phys == 0xA703C0E8, f"Expected SecDtb 0xA703C0E8, got 0x{dtb_phys:x}"
    return {
        "xblcore_te_phys": f"0x{0xA7000000 + te_off:08x}",
        "sched_intf_phys": f"0x{sched_phys:08x}",
        "sec_dtb_phys": f"0x{dtb_phys:08x}",
    }


def verify_gpt4_templates() -> dict:
    part_dir = ROOT / "partition_table"
    expectations = [
        ("Both_GPT_main4_A.bin", "unified-3hole", "a"),
        ("Both_GPT_main4_B.bin", "unified-3hole", "b"),
    ]
    results = {}
    for fname, exp_layout, exp_slot in expectations:
        fpath = part_dir / fname
        if not fpath.is_file():
            continue
        raw = fpath.read_bytes()
        gpt = gpt_tool.parse_gpt_bytes(raw)
        ver = gpt_tool.verify_gpt(gpt, expect_layout=exp_layout, expect_slot=exp_slot)
        assert ver["ok"], f"{fname} verification failed: {ver['errors']}"
        results[fname] = {
            "size": len(raw),
            "sha256": sha256_bytes(raw),
            "layout": ver["layout"],
            "active_slot": ver["active_slot"],
            "part_count": ver["part_count"],
            "ok": True,
        }

    base_a = part_dir / "Both_GPT_main4_A.bin"
    if base_a.is_file():
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            factory = gpt_tool.parse_gpt_bytes(base_a.read_bytes())
            lp = factory.find_entry("last_parti")
            assert lp is not None, "Both_GPT_main4_A.bin missing last_parti"
            prev_last = max(
                e.last_lba for e in factory.entries if not e.is_empty and e.name != "last_parti"
            )
            factory.last_usable_lba = prev_last
            factory.backup_lba = prev_last + 5
            lp.first_lba = prev_last + 1
            lp.last_lba = prev_last
            for e in factory.entries:
                if not e.is_empty:
                    e.attrs &= ~gpt_tool.PART_ATT_AB_ALL_MASK
            factory.recompute_crcs()

            factory_path = tmp_dir / "factory_gpt_main4.bin"
            factory_path.write_bytes(factory.serialize())

            f_ver = gpt_tool.verify_gpt(gpt_tool.parse_gpt_bytes(factory_path.read_bytes()))
            assert f_ver["ok"], f"Synthetic factory GPT verify failed: {f_ver['errors']}"
            assert f_ver["active_slot"] == "a" and f_ver["active_slot_source"] == "type_guid"
            assert any("last_parti" in w for w in f_ver["warnings"])

            out_dir = tmp_dir / "both_out"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = gpt_tool.main(
                    ["patch", str(factory_path), "--both", "--with-backup", "--out-dir", str(out_dir)]
                )
            assert rc == 0
            for fname, exp_slot in (
                ("Both_GPT_main4_A.bin", "a"),
                ("Both_GPT_backup4_A.bin", "a"),
                ("Both_GPT_main4_B.bin", "b"),
                ("Both_GPT_backup4_B.bin", "b"),
            ):
                p = out_dir / fname
                assert p.is_file(), f"Missing {fname}"
                v = gpt_tool.verify_gpt(
                    gpt_tool.parse_gpt_bytes(p.read_bytes()),
                    expect_layout="unified-3hole",
                    expect_slot=exp_slot,
                )
                assert v["ok"], f"{fname} verification failed: {v['errors']}"

            out_dir_exp = tmp_dir / "both_expanded"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = gpt_tool.main(
                    [
                        "patch",
                        str(factory_path),
                        "--both",
                        "--disk-sectors",
                        "1048576",
                        "--out-dir",
                        str(out_dir_exp),
                    ]
                )
            assert rc == 0
            for fname, exp_slot in (
                ("Both_GPT_main4_A.bin", "a"),
                ("Both_GPT_main4_B.bin", "b"),
            ):
                g_exp = gpt_tool.parse_gpt_bytes((out_dir_exp / fname).read_bytes())
                v_exp = gpt_tool.verify_gpt(
                    g_exp, expect_layout="unified-3hole", expect_slot=exp_slot
                )
                assert v_exp["ok"] and not v_exp["warnings"], f"{fname} expanded verify: {v_exp}"
                lp_exp = g_exp.find_entry("last_parti")
                assert lp_exp is not None and lp_exp.first_lba <= lp_exp.last_lba == 1048570

            # 1. Symbolic factory patch4.xml validation + optional --disk-sectors
            lp_abs_off = 2 * factory.sector_size + lp.index * factory.part_entry_size + 40
            lp_rel_sec = lp_abs_off // factory.sector_size
            lp_rel_off = lp_abs_off % factory.sector_size
            arr_bytes = factory.num_part_entries * factory.part_entry_size
            sym_patch_xml = tmp_dir / "patch4_sym.xml"
            sym_patch_xml.write_text(
                f"""<?xml version="1.0" ?>
<patches>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="{lp_rel_off}" filename="gpt_main4.bin" physical_partition_number="4" size_in_bytes="8" start_sector="{lp_rel_sec}" value="NUM_DISK_SECTORS-6." what="Update last partition {lp.index + 1} 'last_parti' with actual size in Primary Header."/>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="48" filename="gpt_main4.bin" physical_partition_number="4" size_in_bytes="8" start_sector="1" value="NUM_DISK_SECTORS-6." what="Update Primary Header with LastUseableLBA."/>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="48" filename="DISK" physical_partition_number="4" size_in_bytes="8" start_sector="1" value="NUM_DISK_SECTORS-6." what="Update Primary Header with LastUseableLBA."/>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="32" filename="gpt_main4.bin" physical_partition_number="4" size_in_bytes="8" start_sector="1" value="NUM_DISK_SECTORS-1." what="Update Primary Header with BackupGPT Header Location."/>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="72" filename="gpt_backup4.bin" physical_partition_number="4" size_in_bytes="8" start_sector="4" value="NUM_DISK_SECTORS-5." what="Update Backup Header with Partition Array Location."/>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="88" filename="gpt_main4.bin" physical_partition_number="4" size_in_bytes="4" start_sector="1" value="CRC32(2,{arr_bytes})" what="Update Primary Header with CRC of Partition Array."/>
</patches>
""",
                encoding="utf-8",
            )
            out_dir_sym = tmp_dir / "both_sym_xml"
            sym_buf = io.StringIO()
            with contextlib.redirect_stdout(sym_buf):
                rc = gpt_tool.main(
                    [
                        "patch",
                        str(factory_path),
                        "--both",
                        "--with-backup",
                        "--patch-xml",
                        str(sym_patch_xml),
                        "--out-dir",
                        str(out_dir_sym),
                    ]
                )
            assert rc == 0 and "NUM_DISK_SECTORS" in sym_buf.getvalue()
            for fname, exp_slot in (
                ("Both_GPT_main4_A.bin", "a"),
                ("Both_GPT_backup4_A.bin", "a"),
                ("Both_GPT_main4_B.bin", "b"),
                ("Both_GPT_backup4_B.bin", "b"),
            ):
                v_sym = gpt_tool.verify_gpt(
                    gpt_tool.parse_gpt_bytes((out_dir_sym / fname).read_bytes()),
                    expect_layout="unified-3hole",
                    expect_slot=exp_slot,
                )
                assert v_sym["ok"], f"{fname} sym patch-xml failed: {v_sym['errors']}"

            out_dir_sym_exp = tmp_dir / "both_sym_exp"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = gpt_tool.main(
                    [
                        "patch",
                        str(factory_path),
                        "--both",
                        "--patch-xml",
                        str(sym_patch_xml),
                        "--disk-sectors",
                        "1048576",
                        "--out-dir",
                        str(out_dir_sym_exp),
                    ]
                )
            assert rc == 0
            for fname, exp_slot in (("Both_GPT_main4_A.bin", "a"), ("Both_GPT_main4_B.bin", "b")):
                g_se = gpt_tool.parse_gpt_bytes((out_dir_sym_exp / fname).read_bytes())
                v_se = gpt_tool.verify_gpt(g_se, expect_layout="unified-3hole", expect_slot=exp_slot)
                assert v_se["ok"] and not v_se["warnings"]
                lp_se = g_se.find_entry("last_parti")
                assert lp_se is not None and lp_se.last_lba == 1048570

            # 2. Concrete/resolved patch4.xml auto-detects disk_sectors=1048576
            concrete_patch_xml = tmp_dir / "patch4_concrete.xml"
            concrete_patch_xml.write_text(
                f"""<?xml version="1.0" ?>
<patches>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="32" filename="gpt_main4.bin" physical_partition_number="4" size_in_bytes="8" start_sector="1" value="1048575." what="Update Primary Header with BackupGPT Header Location."/>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="48" filename="gpt_main4.bin" physical_partition_number="4" size_in_bytes="8" start_sector="1" value="1048570." what="Update Primary Header with LastUseableLBA."/>
</patches>
""",
                encoding="utf-8",
            )
            out_dir_conc = tmp_dir / "both_conc_xml"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = gpt_tool.main(
                    [
                        "patch",
                        str(factory_path),
                        "--both",
                        "--patch-xml",
                        str(concrete_patch_xml),
                        "--out-dir",
                        str(out_dir_conc),
                    ]
                )
            assert rc == 0
            for fname, exp_slot in (("Both_GPT_main4_A.bin", "a"), ("Both_GPT_main4_B.bin", "b")):
                g_c = gpt_tool.parse_gpt_bytes((out_dir_conc / fname).read_bytes())
                v_c = gpt_tool.verify_gpt(g_c, expect_layout="unified-3hole", expect_slot=exp_slot)
                assert v_c["ok"] and not v_c["warnings"]
                lp_c = g_c.find_entry("last_parti")
                assert lp_c is not None and lp_c.last_lba == 1048570

            # 3. Readback rawprogram4.xml auto-detects disk_sectors=1048576
            lp_sectors = 1048570 - lp.first_lba + 1
            readback_raw_xml = tmp_dir / "rawprogram4_readback.xml"
            readback_raw_xml.write_text(
                f"""<?xml version="1.0" ?>
<data>
  <program SECTOR_SIZE_IN_BYTES="{factory.sector_size}" filename="last_parti.img" label="last_parti" num_partition_sectors="{lp_sectors}" physical_partition_number="4" start_sector="{lp.first_lba}" />
</data>
""",
                encoding="utf-8",
            )
            out_dir_raw = tmp_dir / "both_raw_xml"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = gpt_tool.main(
                    [
                        "patch",
                        str(factory_path),
                        "--both",
                        "--patch-xml",
                        str(readback_raw_xml),
                        "--out-dir",
                        str(out_dir_raw),
                    ]
                )
            assert rc == 0
            for fname, exp_slot in (("Both_GPT_main4_A.bin", "a"), ("Both_GPT_main4_B.bin", "b")):
                g_r = gpt_tool.parse_gpt_bytes((out_dir_raw / fname).read_bytes())
                v_r = gpt_tool.verify_gpt(g_r, expect_layout="unified-3hole", expect_slot=exp_slot)
                assert v_r["ok"] and not v_r["warnings"]
                lp_r = g_r.find_entry("last_parti")
                assert lp_r is not None and lp_r.last_lba == 1048570

            # 4. Mismatched patch4.xml byte_offset must fail validation
            bad_patch_xml = tmp_dir / "patch4_bad.xml"
            bad_patch_xml.write_text(
                f"""<?xml version="1.0" ?>
<patches>
  <patch SECTOR_SIZE_IN_BYTES="{factory.sector_size}" byte_offset="{lp_rel_off + 128}" filename="gpt_main4.bin" physical_partition_number="4" size_in_bytes="8" start_sector="{lp_rel_sec}" value="NUM_DISK_SECTORS-6." what="Update last partition 'last_parti' with actual size in Primary Header."/>
</patches>
""",
                encoding="utf-8",
            )
            bad_info = gpt_tool.parse_patch_xml(
                bad_patch_xml, arr_sectors=gpt_tool._compute_arr_sectors(factory)
            )
            try:
                gpt_tool.validate_patch_xml_against_gpt(bad_info, factory)
                raise AssertionError("Expected ValueError for mismatched last_parti byte_offset")
            except ValueError:
                pass

            # 5. Bit-for-bit parity with hand-edited Both_GPT_main4_A.bin / Both_GPT_main4_B.bin
            base_b = part_dir / "Both_GPT_main4_B.bin"
            if base_b.is_file():
                a_raw = base_a.read_bytes()
                b_raw = base_b.read_bytes()
                ga_keep = gpt_tool.parse_gpt_bytes(a_raw)
                gpt_tool.switch_active_slot(ga_keep, "a")
                ga_keep.recompute_crcs()
                assert sha256_bytes(ga_keep.serialize()) == sha256_bytes(a_raw)

                gb_from_a = gpt_tool.parse_gpt_bytes(a_raw)
                gpt_tool.switch_active_slot(gb_from_a, "b", mark_inactive_unbootable=True)
                gb_from_a.recompute_crcs()
                assert sha256_bytes(gb_from_a.serialize()) == sha256_bytes(b_raw)

            # 6. Symbolic --patch-xml WITHOUT --with-backup auto-emits backup + EDL GPT-only XMLs
            out_dir_edl_auto = tmp_dir / "both_sym_auto_edl"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = gpt_tool.main(
                    [
                        "patch",
                        str(factory_path),
                        "--both",
                        "--patch-xml",
                        str(sym_patch_xml),
                        "--out-dir",
                        str(out_dir_edl_auto),
                    ]
                )
            assert rc == 0
            for req_name in (
                "Both_GPT_main4_A.bin",
                "Both_GPT_backup4_A.bin",
                "Both_GPT_main4_B.bin",
                "Both_GPT_backup4_B.bin",
                "rawprogram4_gpt_A.xml",
                "rawprogram4_gpt_B.xml",
                "patch4_disk.xml",
            ):
                assert (out_dir_edl_auto / req_name).is_file(), f"Missing auto EDL artifact: {req_name}"

            # 7. --fastboot-both emits 45056-byte compacted gpt_both4 safe for Xiaomi abl.elf PatchGpt
            out_dir_fb = tmp_dir / "fastboot_both"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = gpt_tool.main(
                    [
                        "patch",
                        str(factory_path),
                        "--both",
                        "--fastboot-both",
                        "--out-dir",
                        str(out_dir_fb),
                    ]
                )
            assert rc == 0
            for fname, exp_slot in (
                ("Fastboot_GPT_both4_A.bin", "a"),
                ("Fastboot_GPT_both4_B.bin", "b"),
            ):
                fb_path = out_dir_fb / fname
                assert fb_path.is_file(), f"Missing {fname}"
                fb_raw = fb_path.read_bytes()
                assert len(fb_raw) == 45056, f"{fname} size {len(fb_raw)} != 45056"
                with contextlib.redirect_stdout(io.StringIO()):
                    vrc = gpt_tool.main(
                        [
                            "verify",
                            str(fb_path),
                            "--expect-layout",
                            "unified-3hole",
                            "--expect-slot",
                            exp_slot,
                        ]
                    )
                assert vrc == 0
                pair = gpt_tool.parse_gpt_both_bytes(fb_raw)
                assert pair is not None
                fb_main, _fb_bak = pair
                # Simulate Xiaomi abl.elf PatchGpt scan (stops at first entry where TypeGUID==0 and Name[0..7]==0)
                stop_idx = None
                for ent in fb_main.entries:
                    if ent.type_guid == b"\x00" * 16 and ent.name_raw[:8] == b"\x00" * 8:
                        stop_idx = ent.index
                        break
                assert stop_idx is not None and stop_idx > 0
                trailing_ent = fb_main.entries[stop_idx - 1]
                assert trailing_ent.name == "last_parti", f"Xiaomi PatchGpt would corrupt {trailing_ent.name}!"
                # Simulate PatchGpt extending trailing_ent to NumSectors - 8 (for 1048576-sector 4K LUN4)
                sim = fb_main.clone()
                sim.backup_lba = 1048576 - 1
                sim.last_usable_lba = 1048576 - 6
                sim.entries[stop_idx - 1].last_lba = 1048576 - 6
                sim.recompute_crcs()
                sim_ver = gpt_tool.verify_gpt(sim, expect_layout="unified-3hole", expect_slot=exp_slot)
                assert sim_ver["ok"] and not sim_ver["warnings"], f"Simulated PatchGpt failed: {sim_ver}"

        results["gpt_tool_both_self_test"] = "passed"
    return results


def verify_single_device(cfg: dict, out_root: Path, variant: str) -> dict:
    soc = cfg["soc"]
    device = cfg["device"]
    product_out = out_root / "target" / "product" / soc / device / variant
    img_name = cfg["bootimg"]["output_image_name"]
    fd_name = cfg["bootimg"]["intermediate_fd_name"]
    hv = device_config.parse_int(cfg["bootimg"]["header_version"])
    img_path = product_out / "images" / img_name
    assert img_path.is_file(), f"Missing built boot image: {img_path}"

    img_res = inspect_target_image(img_path, cfg)

    fd_path = product_out / "intermediates" / fd_name
    assert fd_path.is_file(), f"Missing intermediate FD: {fd_path}"
    fd_sha = sha256_bytes(fd_path.read_bytes())
    assert fd_sha == img_res["fd_sha256"], f"{fd_name} does not match {img_name} FD payload"

    vcfg = cfg["verify"]
    report = {
        "target": {
            "soc": soc,
            "device": device,
            "variant": variant,
        },
        f"v{hv}_image": img_res,
        "intermediate_fd": {
            "file": str(fd_path),
            "size": fd_path.stat().st_size,
            "sha256": fd_sha,
        },
    }
    if vcfg.get("check_sec_finder_unit", False):
        report["sec_finder_unit"] = verify_tb522_sec_protocol_finder()
    if vcfg.get("check_gpt4_templates", False):
        gpt4_res = verify_gpt4_templates()
        if gpt4_res:
            report["gpt4_templates"] = gpt4_res

    rep_path = product_out / "intermediates" / "verification_report.json"
    rep_path.parent.mkdir(parents=True, exist_ok=True)
    rep_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def main() -> None:
    parser = argparse.ArgumentParser(description="Verify rebuilt PABL-FB images and intermediates.")
    parser.add_argument("--device-spec", default="", help="Device profile '<soc>/<device>' (overrides --soc/--device)")
    parser.add_argument("--soc", default="sm8750", help="Target SoC directory under output/target/product/")
    parser.add_argument("--device", default="lenovo-tb522", help="Target device directory")
    parser.add_argument("--variant", default="nosb_debug", help="Target build variant directory")
    parser.add_argument("--output-root", default=str(OUT), help="Root output directory")
    parser.add_argument("--all-built", action="store_true", help="Verify every configured device with a built image")
    args = parser.parse_args()

    out_root = Path(args.output_root)

    if args.all_built:
        results = {}
        for spec in device_config.list_device_specs():
            cfg = device_config.load_device_spec(spec)
            img_path = (
                out_root
                / "target"
                / "product"
                / cfg["soc"]
                / cfg["device"]
                / args.variant
                / "images"
                / cfg["bootimg"]["output_image_name"]
            )
            if img_path.is_file():
                results[spec] = verify_single_device(cfg, out_root, args.variant)
        assert results, f"No built device images found under {out_root}"
        print(json.dumps(results, indent=2))
        print("ALL VERIFICATION CHECKS PASSED.")
        return

    if args.device_spec.strip():
        cfg = device_config.load_device_spec(args.device_spec.strip())
    else:
        cfg = device_config.load_device_config(args.soc, args.device)

    report = verify_single_device(cfg, out_root, args.variant)

    # Preserve legacy default behavior: when verifying default sm8750/lenovo-tb522,
    # also verify freshly built sm8750/nubia-rm10 if present alongside it.
    if not args.device_spec.strip() and cfg["soc"] == "sm8750" and cfg["device"] == "lenovo-tb522":
        rm10_cfg = device_config.load_device_config("sm8750", "nubia-rm10")
        tb_img = Path(report["v4_image"]["file"])
        rm10_img = (
            out_root
            / "target"
            / "product"
            / "sm8750"
            / "nubia-rm10"
            / args.variant
            / "images"
            / rm10_cfg["bootimg"]["output_image_name"]
        )
        if rm10_img.is_file() and rm10_img.stat().st_mtime >= tb_img.stat().st_mtime - 120:
            report["rm10_v3"] = verify_single_device(rm10_cfg, out_root, args.variant)
            rep_path = (
                out_root
                / "target"
                / "product"
                / cfg["soc"]
                / cfg["device"]
                / args.variant
                / "intermediates"
                / "verification_report.json"
            )
            rep_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(report, indent=2))
    print("ALL VERIFICATION CHECKS PASSED.")


if __name__ == "__main__":
    main()
