#!/usr/bin/env python3
"""
Parameterized multi-module static recompilation pipeline for .hack//IMOQ (Europe PAL).
Supports:
  - infection  (HACK.01E + PRG_PR/{DEMO,TOPPAGE,DESKTOP,GCMN}.PRG -> generated/pal/)
  - mutation   (HACK.02E + PRG_PR/{DEMO,TOPPAGE,DESKTOP,GCMN}.PRG -> generated/pal/mutation/)
  - outbreak   (HACK.03E + PRG_PR/{DEMO,TOPPAGE,DESKTOP,GCMN}.PRG -> generated/pal/outbreak/)
  - quarantine (HACK.04E + PRG_PR/{DEMO,TOPPAGE,DESKTOP,GCMN}.PRG -> generated/pal/quarantine/)

Per-game profiles live in tools/scripts/pal_profiles/<game>.json.
"""

from __future__ import annotations
import argparse
import json
import re
import shutil
import struct
import subprocess
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PROFILES_DIR = Path(__file__).resolve().parent / "pal_profiles"
ANALYZER_EXE = ROOT / "build" / "tools" / "ps2xAnalyzer" / "ps2_analyzer.exe"
RECOMP_EXE = ROOT / "build" / "tools" / "ps2xRecomp" / "ps2_recomp.exe"

LANG_ALIASES: dict[str, str] = {
    "e": "E", "en": "E", "eng": "E", "english": "E",
    "f": "F", "fr": "F", "fra": "F", "fre": "F", "french": "F",
    "g": "G", "de": "G", "deu": "G", "ger": "G", "german": "G",
    "i": "I", "it": "I", "ita": "I", "italian": "I",
    "s": "S", "es": "S", "esp": "S", "spa": "S", "spanish": "S",
}
LANG_NAMES: dict[str, str] = {
    "E": "English",
    "F": "French",
    "G": "German",
    "I": "Italian",
    "S": "Spanish",
}

SHT_NULL = 0
SHT_PROGBITS = 1
SHT_SYMTAB = 2
SHT_STRTAB = 3
SHT_NOBITS = 8

STB_GLOBAL = 1
STT_FUNC = 2

SHF_WRITE = 0x1
SHF_ALLOC = 0x2
SHF_EXECINSTR = 0x4

PT_LOAD = 1
PF_X, PF_W, PF_R = 1, 2, 4


def align_up(v: int, a: int) -> int:
    return v if a <= 1 else (v + a - 1) & ~(a - 1)


def parse_hex_int(val: int | str) -> int:
    return val if isinstance(val, int) else int(val, 0)


def build_elf32(entry: int, segments: list[dict], sections: list[dict], out_path: Path,
                symbols: list[tuple[str, int, int, int]] | None = None):
    """
    Build a clean little-endian MIPS ELF32 file with explicit segments, sections,
    and optional STT_FUNC symbols: list of (name, vaddr, size, shndx_1based).
    """
    ehdr_size = 52
    phdr_size = 32
    shdr_size = 40

    shstr = bytearray(b"\0")
    sh_names = [0]
    for sec in sections:
        sh_names.append(len(shstr))
        shstr.extend(sec["name"].encode("ascii") + b"\0")
    symtab_name_off = 0
    strtab_name_off = 0
    if symbols:
        symtab_name_off = len(shstr)
        shstr.extend(b".symtab\0")
        strtab_name_off = len(shstr)
        shstr.extend(b".strtab\0")
    shstr_name_off = len(shstr)
    shstr.extend(b".shstrtab\0")

    phoff = ehdr_size
    cur = align_up(phoff + len(segments) * phdr_size, 0x100)

    body = bytearray(cur)
    seg_offsets = []
    for seg in segments:
        if seg["data"] is not None:
            cur = align_up(len(body), max(16, seg.get("align", 16)))
            body.extend(b"\0" * (cur - len(body)))
            seg_off = len(body)
            body.extend(seg["data"])
            seg_offsets.append(seg_off)
        else:
            seg_offsets.append(0)

    sh_file_offs = []
    for sec in sections:
        if sec["type"] == SHT_NOBITS or sec["size"] == 0:
            sh_file_offs.append(0)
            continue
        found = None
        for idx, seg in enumerate(segments):
            if seg["data"] is not None:
                s_start = seg["vaddr"]
                s_end = s_start + len(seg["data"])
                if sec["vaddr"] >= s_start and sec["vaddr"] + sec["size"] <= s_end:
                    found = seg_offsets[idx] + (sec["vaddr"] - s_start)
                    break
        if found is None:
            raise ValueError(f"Section {sec['name']} at 0x{sec['vaddr']:08X} not covered by any data segment")
        sh_file_offs.append(found)

    symtab_off = 0
    symtab_bytes = bytearray()
    strtab_off = 0
    strtab_bytes = bytearray(b"\0")
    if symbols:
        symtab_bytes.extend(b"\0" * 16)
        for sname, sva, ssz, sshndx in symbols:
            noff = len(strtab_bytes)
            strtab_bytes.extend(sname.encode("ascii") + b"\0")
            info = (STB_GLOBAL << 4) | STT_FUNC
            symtab_bytes.extend(struct.pack("<IIIBBH", noff, sva, ssz, info, 0, sshndx))
        symtab_off = align_up(len(body), 4)
        body.extend(b"\0" * (symtab_off - len(body)))
        body.extend(symtab_bytes)
        strtab_off = align_up(len(body), 4)
        body.extend(b"\0" * (strtab_off - len(body)))
        body.extend(strtab_bytes)

    shstr_off = align_up(len(body), 4)
    body.extend(b"\0" * (shstr_off - len(body)))
    body.extend(shstr)

    shoff = align_up(len(body), 4)
    body.extend(b"\0" * (shoff - len(body)))

    extra_sh = 2 if symbols else 0
    shnum = 1 + len(sections) + extra_sh + 1
    shstrndx = shnum - 1

    ident = b"\x7fELF\x01\x01\x01" + b"\0" * 9
    ehdr = struct.pack(
        "<16sHHIIIIIHHHHHH",
        ident, 2, 8, 1,
        entry, phoff, shoff,
        0x20924001, ehdr_size, phdr_size, len(segments), shdr_size, shnum, shstrndx
    )
    body[0:ehdr_size] = ehdr

    for idx, seg in enumerate(segments):
        fsz = len(seg["data"]) if seg["data"] is not None else 0
        msz = seg["memsz"]
        ph = struct.pack(
            "<8I",
            PT_LOAD, seg_offsets[idx], seg["vaddr"], seg["vaddr"],
            fsz, msz, seg["flags"], seg.get("align", 16)
        )
        p = phoff + idx * phdr_size
        body[p:p + phdr_size] = ph

    body.extend(b"\0" * shdr_size)
    for idx, sec in enumerate(sections):
        sh = struct.pack(
            "<10I",
            sh_names[idx + 1], sec["type"], sec["flags"], sec["vaddr"],
            sh_file_offs[idx], sec["size"], 0, 0, sec.get("align", 16), 0
        )
        body.extend(sh)
    if symbols:
        strtab_shndx = 1 + len(sections) + 1
        body.extend(struct.pack(
            "<10I",
            symtab_name_off, SHT_SYMTAB, 0, 0,
            symtab_off, len(symtab_bytes), strtab_shndx, 1, 4, 16
        ))
        body.extend(struct.pack(
            "<10I",
            strtab_name_off, SHT_STRTAB, 0, 0,
            strtab_off, len(strtab_bytes), 0, 0, 1, 0
        ))
    body.extend(struct.pack(
        "<10I",
        shstr_name_off, SHT_STRTAB, 0, 0,
        shstr_off, len(shstr), 0, 0, 1, 0
    ))

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(body)
    print(f"[elf] Wrote {out_path.name} ({len(body)} bytes, entry=0x{entry:08X}, syms={len(symbols) if symbols else 0})")


def inspect_base_elf(elf_path: Path) -> dict:
    """Automatically extract PH[0], overlay slot bounds, .text/.init/.ctors, and iSuspendThread info."""
    raw = elf_path.read_bytes()
    assert raw[:4] == b"\x7fELF", f"{elf_path} is not ELF"
    e_entry, e_phoff, _e_shoff, _e_flags, _ehsz, e_phentsize, e_phnum = struct.unpack_from("<IIIIHHH", raw, 24)
    ph0 = struct.unpack_from("<8I", raw, e_phoff)
    _, p_off, base_va, _, p_filesz, p_memsz, _, _ = ph0
    img = raw[p_off:p_off + p_filesz]
    file_end = base_va + p_filesz
    mem_end = base_va + p_memsz

    # Overlay virtual range from PH[1..N-1]
    ovl_lo = mem_end
    ovl_hi = mem_end
    for i in range(1, e_phnum):
        ph = struct.unpack_from("<8I", raw, e_phoff + i * e_phentsize)
        if ph[0] == PT_LOAD and ph[5] > 0:
            ovl_lo = min(ovl_lo, ph[2])
            ovl_hi = max(ovl_hi, ph[2] + ph[5])

    # 1. End of .text: PS2 SDK interrupt/exception tail stub
    pat_text_end = struct.pack("<5I", 0x3C1D0008, 0x0060F809, 0x27BD1FC0, 0x2403FFF8, 0x0000000C)
    idx_te = img.find(pat_text_end)
    if idx_te < 0:
        raise RuntimeError(f"Could not auto-detect .text end in {elf_path}")
    text_end = base_va + align_up(idx_te + 20, 16)

    # 2. .ctors table from CodeWarrior __call_static_initializers at 0x001002A0
    def decode_lui_addiu(va_lui: int, va_addiu: int) -> int:
        w1 = struct.unpack_from("<I", img, va_lui - base_va)[0]
        w2 = struct.unpack_from("<I", img, va_addiu - base_va)[0]
        assert (w1 >> 26) == 15 and (w2 >> 26) == 9, (
            f"Unexpected ctor loader instruction at 0x{va_lui:08X}: 0x{w1:08X} 0x{w2:08X}"
        )
        hi = (w1 & 0xFFFF) << 16
        lo = w2 & 0xFFFF
        if lo & 0x8000:
            lo -= 0x10000
        return (hi + lo) & 0xFFFFFFFF

    ctors_start = decode_lui_addiu(0x001002A8, 0x001002AC)
    ctors_end = decode_lui_addiu(0x001002B0, 0x001002B4)
    ctors: list[int] = []
    for va in range(ctors_start, ctors_end, 4):
        ptr = struct.unpack_from("<I", img, va - base_va)[0]
        if ptr != 0:
            ctors.append(ptr)
    if not ctors:
        raise RuntimeError(f"No static constructors found in [{ctors_start:#x}..{ctors_end:#x}) of {elf_path}")
    init_start = min(ctors)
    init_end = ctors_start
    assert text_end <= init_start < init_end <= file_end, (
        f"Invalid section bounds: text_end={text_end:#x} init=[{init_start:#x}..{init_end:#x}) file_end={file_end:#x}"
    )

    # 3. Atomic iSuspendThread syscall (-0x38) and BIOS-bug workaround wrapper
    pat_sys38 = struct.pack("<4I", 0x2403FFC8, 0x0000000C, 0x03E00008, 0x00000000)
    idx_s = img.find(pat_sys38)
    sys38_va = base_va + idx_s if idx_s >= 0 else None
    isuspend_wrap_va = None
    if sys38_va is not None:
        jal_sys38 = 0x0C000000 | ((sys38_va >> 2) & 0x03FFFFFF)
        pat_wrap = struct.pack(
            "<9I",
            0x27BDFFE0, 0xFFBF0010, 0xFFB00000, 0x2403FFD1,
            0x0000000C, 0x0040802D, 0x12040005, 0x2E020100,
            jal_sys38,
        )
        idx_w = img.find(pat_wrap)
        if idx_w >= 0:
            isuspend_wrap_va = base_va + idx_w

    return {
        "raw": raw,
        "img": img,
        "entry": e_entry,
        "file_off": p_off,
        "base_va": base_va,
        "text_end": text_end,
        "init_start": init_start,
        "init_end": init_end,
        "ctors": sorted(set(ctors)),
        "file_end": file_end,
        "mem_end": mem_end,
        "ovl_lo": ovl_lo,
        "ovl_hi": ovl_hi,
        "sys38_va": sys38_va,
        "isuspend_wrap_va": isuspend_wrap_va,
    }


def build_base_recomp_elf(base_info: dict, elf_name: str, elf_out_dir: Path) -> Path:
    base = base_info["base_va"]
    img = base_info["img"]
    text_end = base_info["text_end"]
    init_start = base_info["init_start"]
    init_end = base_info["init_end"]
    file_end = base_info["file_end"]
    mem_end = base_info["mem_end"]

    segments = [
        {"vaddr": base, "data": img, "memsz": mem_end - base, "flags": PF_R | PF_W | PF_X, "align": 0x80},
    ]
    sections = [
        {"name": ".text", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_EXECINSTR,
         "vaddr": base, "size": text_end - base, "align": 16},
        {"name": ".data", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_WRITE,
         "vaddr": text_end, "size": init_start - text_end, "align": 16},
        {"name": ".init", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_EXECINSTR,
         "vaddr": init_start, "size": init_end - init_start, "align": 16},
        {"name": ".ctors_tail", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_WRITE,
         "vaddr": init_end, "size": file_end - init_end, "align": 16},
        {"name": ".bss", "type": SHT_NOBITS, "flags": SHF_ALLOC | SHF_WRITE,
         "vaddr": file_end, "size": mem_end - file_end, "align": 16},
    ]
    out_path = elf_out_dir / f"{elf_name}.recomp.elf"
    build_elf32(base_info["entry"], segments, sections, out_path)
    return out_path


def parse_mwo3(prg_path: Path) -> dict:
    d = prg_path.read_bytes()
    assert d[:4] == b"MWo3", f"{prg_path} is not MWo3"
    kind, load, text_sz, data_sz, bss_sz, ctor_a, ctor_b = struct.unpack_from("<7I", d, 4)
    name = d[0x20:0x40].split(b"\0", 1)[0].decode("ascii", "replace")
    ctors = []
    if ctor_a >= load and ctor_b > ctor_a and (ctor_b - load) <= len(d):
        for a in range(ctor_a, ctor_b, 4):
            p = struct.unpack_from("<I", d, a - load)[0]
            if p != 0:
                ctors.append(p)
    return {
        "path": prg_path, "data": d, "name": name, "load": load,
        "text_sz": text_sz, "data_sz": data_sz, "bss_sz": bss_sz,
        "ctor_a": ctor_a, "ctor_b": ctor_b, "ctors": ctors,
    }


def build_overlay_elf(mw: dict, elf_name: str, elf_out_dir: Path) -> Path:
    d = mw["data"]
    load = mw["load"]
    text_start = load + 0x40
    text_end = text_start + mw["text_sz"]
    file_end = load + len(d)
    ctors = mw["ctors"]

    segments = [
        {"vaddr": load, "data": d, "memsz": len(d) + mw["bss_sz"], "flags": PF_R | PF_W | PF_X, "align": 0x80},
    ]
    sections = [
        {"name": ".mwo3_hdr", "type": SHT_PROGBITS, "flags": SHF_ALLOC,
         "vaddr": load, "size": 0x40, "align": 16},
        {"name": ".text", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_EXECINSTR,
         "vaddr": text_start, "size": mw["text_sz"], "align": 16},
    ]
    symbols = []
    if ctors:
        init_start = min(ctors)
        init_end = mw["ctor_a"]
        assert text_end <= init_start < init_end <= file_end
        if init_start > text_end:
            sections.append({"name": ".data", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_WRITE,
                             "vaddr": text_end, "size": init_start - text_end, "align": 16})
        init_shndx = 1 + len(sections)
        sections.append({"name": ".init", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_EXECINSTR,
                         "vaddr": init_start, "size": init_end - init_start, "align": 16})
        if file_end > init_end:
            sections.append({"name": ".ctors", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_WRITE,
                             "vaddr": init_end, "size": file_end - init_end, "align": 16})
        sorted_ctors = sorted(set(ctors))
        for i, c in enumerate(sorted_ctors):
            limit = sorted_ctors[i + 1] if i + 1 < len(sorted_ctors) else init_end
            end_va = limit
            for va in range(c, limit, 4):
                if struct.unpack_from("<I", d, va - load)[0] == 0x03E00008:
                    end_va = min(limit, va + 8)
                    break
            symbols.append((f"ovl_ctor_{c:08X}", c, end_va - c, init_shndx))
    else:
        if file_end > text_end:
            sections.append({"name": ".data", "type": SHT_PROGBITS, "flags": SHF_ALLOC | SHF_WRITE,
                             "vaddr": text_end, "size": file_end - text_end, "align": 16})

    if mw["bss_sz"] > 0:
        sections.append({"name": ".bss", "type": SHT_NOBITS, "flags": SHF_ALLOC | SHF_WRITE,
                         "vaddr": file_end, "size": mw["bss_sz"], "align": 16})

    out_path = elf_out_dir / elf_name
    build_elf32(load + 0x80, segments, sections, out_path, symbols=symbols if symbols else None)
    return out_path


def scan_missed_functions(buf: bytes, base_va: int, file_off_base: int, text_start: int, text_end: int) -> set[int]:
    """Find MIPS function starts (non-leaf prologues and 16-byte aligned leaf functions)
    immediately following a jr $ra + delay slot (+ optional nop padding) that are not internal
    branch targets of a preceding function."""
    def get_u32(va: int):
        if va < text_start or va + 4 > text_end:
            return None
        off = file_off_base + (va - base_va)
        if off < 0 or off + 4 > len(buf):
            return None
        return struct.unpack_from("<I", buf, off)[0]

    branch_targets: set[int] = set()
    for va in range(text_start, text_end, 4):
        w = get_u32(va)
        if w is None:
            continue
        op = w >> 26
        is_branch = False
        if op in (4, 5, 6, 7, 20, 21, 22, 23):
            is_branch = True
        elif op == 1 and ((w >> 16) & 0x1F) in (0, 1, 2, 3, 16, 17, 18, 19):
            is_branch = True
        elif op == 17 and ((w >> 21) & 0x1F) == 8:
            is_branch = True
        if is_branch:
            imm = w & 0xFFFF
            if imm & 0x8000:
                imm -= 0x10000
            branch_targets.add(va + 4 + imm * 4)

    found: set[int] = set()
    start_va = (text_start + 7) & ~7
    for va in range(start_va, text_end, 8):
        if va in branch_targets:
            continue
        w0 = get_u32(va)
        if w0 is None or w0 == 0:
            continue
        prev_term = False
        for back in range(2, 7):
            pw = get_u32(va - back * 4)
            if pw is not None and (
                pw == 0x03E00008
                or (pw >> 26) == 2
                or (pw & 0xFFFF0000) == 0x10000000
            ):
                if all(get_u32(va - k * 4) == 0 for k in range(1, back - 1)):
                    prev_term = True
                    break
        if not prev_term:
            continue
        if (w0 & 0xFFFF8000) == 0x27BD8000 or (va & 0xF) == 0:
            found.add(va)
    return found


def looks_like_mips_func_start(buf: bytes, base_va: int, file_off_base: int, va: int, text_start: int, text_end: int) -> bool:
    if va < text_start or va + 4 > text_end or (va & 3) != 0:
        return False
    off = file_off_base + (va - base_va)
    if off < 0 or off + 4 > len(buf):
        return False
    w0 = struct.unpack_from("<I", buf, off)[0]
    if w0 == 0:
        return False
    if (w0 & 0xFFFF8000) == 0x27BD8000:
        return True
    if w0 == 0x03E00008:
        return True
    if off >= 8:
        prev1 = struct.unpack_from("<I", buf, off - 4)[0]
        prev2 = struct.unpack_from("<I", buf, off - 8)[0]
        if prev2 == 0x03E00008 or (prev1 == 0 and (va & 0xF) == 0):
            op = w0 >> 26
            if op in (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                      17, 18, 20, 21, 22, 23, 24, 25, 28, 30, 31,
                      32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 46, 49, 54, 55, 57, 62, 63):
                return True
    return False


def scan_data_code_pointers(buf: bytes, base_va: int, file_off_base: int,
                            data_start: int, data_end: int,
                            target_text_start: int, target_text_end: int,
                            target_buf: bytes, target_base_va: int, target_file_off_base: int) -> set[int]:
    ptrs = set()
    start_off = file_off_base + (data_start - base_va)
    end_off = file_off_base + (data_end - base_va)
    for off in range(start_off, end_off, 4):
        val = struct.unpack_from("<I", buf, off)[0]
        if target_text_start <= val < target_text_end and (val & 3) == 0:
            if looks_like_mips_func_start(target_buf, target_base_va, target_file_off_base,
                                          val, target_text_start, target_text_end):
                ptrs.add(val)
    return ptrs


def scan_direct_jals(buf: bytes, start_off: int, end_off: int, target_lo: int, target_hi: int) -> set[int]:
    tgts = set()
    for off in range(start_off, end_off, 4):
        w = struct.unpack_from("<I", buf, off)[0]
        op = w >> 26
        if op in (2, 3):
            tgt = (w & 0x03FFFFFF) << 2
            if target_lo <= tgt < target_hi:
                tgts.add(tgt)
    return tgts


def scan_lui_addiu_pointers(buf: bytes, start_off: int, end_off: int, target_lo: int, target_hi: int) -> set[int]:
    """Find 32-bit addresses computed via LUI + ADDIU/ORI within 8 instructions (thread entries, callbacks, vtables)."""
    lui_val: dict[int, tuple[int, int]] = {}
    ptrs: set[int] = set()
    for off in range(start_off, end_off, 4):
        w = struct.unpack_from("<I", buf, off)[0]
        op = w >> 26
        rs, rt = (w >> 21) & 31, (w >> 16) & 31
        imm = w & 0xFFFF
        if op == 15:
            lui_val[rt] = (imm << 16, off)
        elif op == 9 and rs in lui_val and off - lui_val[rs][1] <= 32:
            simm = imm - 0x10000 if imm >= 0x8000 else imm
            va = (lui_val[rs][0] + simm) & 0xFFFFFFFF
            if target_lo <= va < target_hi and (va & 3) == 0:
                ptrs.add(va)
            if rt != rs:
                lui_val.pop(rt, None)
        elif op == 13 and rs in lui_val and off - lui_val[rs][1] <= 32:
            va = (lui_val[rs][0] | imm) & 0xFFFFFFFF
            if target_lo <= va < target_hi and (va & 3) == 0:
                ptrs.add(va)
            if rt != rs:
                lui_val.pop(rt, None)
    return ptrs


def run_analyzer(elf_path: Path, toml_path: Path):
    toml_path.parent.mkdir(parents=True, exist_ok=True)
    res = subprocess.run([str(ANALYZER_EXE), str(elf_path), str(toml_path)],
                         capture_output=True, text=True)
    if res.returncode != 0:
        print(res.stdout[-2000:])
        print(res.stderr[-2000:])
        raise RuntimeError(f"ps2_analyzer failed on {elf_path}")
    for line in res.stdout.splitlines():
        if any(k in line for k in ("Extracted", "Discovered", "library functions", "jump tables", "Generated TOML")):
            print(f"  [analyzer:{elf_path.stem}] {line}")


def format_toml_str_list(items: list[str]) -> str:
    if not items:
        return "[]"
    lines = ["["]
    for it in items:
        esc = it.replace("\\", "\\\\").replace('"', '\\"')
        lines.append(f'  "{esc}",')
    lines.append("]")
    return "\n".join(lines)


def write_curated_toml(analyzer_toml_path: Path, out_toml_path: Path,
                       input_elf: Path, output_dir: Path,
                       stubs: list[str], entry_points: list[str],
                       skip: list[str] | None = None):
    raw_txt = analyzer_toml_path.read_text(encoding="utf-8")
    _ = tomllib.loads(raw_txt)

    extra_sections = []
    lines = raw_txt.splitlines()
    for i, line in enumerate(lines):
        s = line.strip()
        if s == "[general]":
            continue
        if s.startswith("[") and s != "[general]":
            extra_sections = lines[i:]
            break

    def _repo_rel_posix(p: Path) -> str:
        try:
            return p.resolve().relative_to(ROOT.resolve()).as_posix()
        except ValueError:
            return p.as_posix()

    toml_lines = [
        "[general]",
        f'input = "{_repo_rel_posix(input_elf)}"',
        f'output = "{_repo_rel_posix(output_dir)}"',
        "single_file_output = false",
        "patch_syscalls = false",
        "patch_cop0 = true",
        "patch_cache = true",
        f"stubs = {format_toml_str_list(stubs)}",
        f"entry_points = {format_toml_str_list(entry_points)}",
        f"skip = {format_toml_str_list(skip or [])}",
        "",
    ]
    if extra_sections:
        toml_lines.extend(extra_sections)
        toml_lines.append("")

    out_toml_path.parent.mkdir(parents=True, exist_ok=True)
    out_toml_path.write_text("\n".join(toml_lines), encoding="utf-8")
    print(f"[toml] Wrote {out_toml_path.name}: {len(stubs)} stubs, {len(entry_points)} entry_points")


def run_recomp(toml_path: Path, output_dir: Path):
    if output_dir.exists():
        shutil.rmtree(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    res = subprocess.run([str(RECOMP_EXE), str(toml_path)],
                         capture_output=True, text=True)
    if res.returncode != 0:
        print(res.stdout[-3000:])
        print(res.stderr[-3000:])
        raise RuntimeError(f"ps2_recomp failed on {toml_path}")
    cpp_count = len(list(output_dir.glob("*.cpp")))
    print(f"[recomp] {toml_path.stem} -> {cpp_count} .cpp files in {output_dir}")


def namespace_wrap_overlay(ovl_dir: Path, ns: str, mwo3_name: str, load_addr: int):
    """
    Wrap an overlay's generated files into C++ namespace `ns` so all overlays
    link cleanly alongside the base ELF with zero symbol collisions, and generate
    `register_<ns>.cpp` that registers an immutable OverlayFunctionTable with PS2Runtime.
    """
    hdr_in = ovl_dir / "ps2_recompiled_functions.h"
    hdr_out = ovl_dir / f"{ns}_functions.h"
    stubs_in = ovl_dir / "ps2_recompiled_stubs.h"
    stubs_out = ovl_dir / f"{ns}_stubs.h"

    def wrap_header(src: Path, dst: Path, guard: str):
        txt = src.read_text(encoding="utf-8")
        decls = [ln for ln in txt.splitlines() if ln.strip().startswith("void ")]
        out = [
            f"#ifndef {guard}",
            f"#define {guard}",
            "",
            "#include <cstdint>",
            "struct R5900Context;",
            "class PS2Runtime;",
            "",
            f"namespace {ns} {{",
        ]
        out.extend(decls)
        out.extend([
            f"}} // namespace {ns}",
            "",
            f"#endif // {guard}",
            "",
        ])
        dst.write_text("\n".join(out), encoding="utf-8")
        src.unlink()

    wrap_header(hdr_in, hdr_out, f"{ns.upper()}_FUNCTIONS_H")
    if stubs_in.exists():
        wrap_header(stubs_in, stubs_out, f"{ns.upper()}_STUBS_H")

    reg_in = ovl_dir / "register_functions.cpp"
    reg_txt = reg_in.read_text(encoding="utf-8")
    m_base = re.search(r"g_ps2RecompiledFunctionTableBase\s*=\s*(0x[0-9a-fA-F]+u);", reg_txt)
    m_end = re.search(r"g_ps2RecompiledFunctionTableEnd\s*=\s*(0x[0-9a-fA-F]+u);", reg_txt)
    m_cnt = re.search(r"g_ps2RecompiledFunctionTableSlotCount\s*=\s*(\d+u);", reg_txt)
    assert m_base and m_end and m_cnt, f"Failed to parse table bounds in {reg_in}"

    assigns = re.findall(r"g_ps2RecompiledFunctionTable\[(\d+)\]\s*=\s*([^;]+);", reg_txt)
    reg_lines = [
        '#include "ps2_runtime.h"',
        f'#include "{ns}_functions.h"',
        "",
        f"namespace {ns} {{",
        f"static constexpr uint32_t kTableBase = {m_base.group(1)};",
        f"static constexpr uint32_t kTableEnd = {m_end.group(1)};",
        f"static constexpr uint32_t kTableSlotCount = {m_cnt.group(1)};",
        f"static PS2Runtime::RecompiledFunction g_table[{m_cnt.group(1)} == 0u ? 1u : {m_cnt.group(1)}] = {{}};",
        "",
        "struct OverlayTableInitializer {",
        "    OverlayTableInitializer() {",
    ]
    for slot, fn_name in assigns:
        reg_lines.append(f"        g_table[{slot}] = {fn_name.strip()};")
    reg_lines.extend([
        "        PS2Runtime::OverlayFunctionTable info{};",
        f'        info.name = "{mwo3_name}";',
        f"        info.loadAddress = 0x{load_addr:08X}u;",
        "        info.tableBase = kTableBase;",
        "        info.tableEnd = kTableEnd;",
        "        info.slotCount = kTableSlotCount;",
        "        info.table = g_table;",
        "        PS2Runtime::registerGlobalOverlayTable(info);",
        "    }",
        "};",
        "static const OverlayTableInitializer g_overlayTableInitializer;",
        f"}} // namespace {ns}",
        "",
        f"void dothack_force_link_{ns}() {{ (void)&{ns}::g_overlayTableInitializer; }}",
        "",
    ])
    (ovl_dir / f"register_{ns}.cpp").write_text("\n".join(reg_lines), encoding="utf-8")
    reg_in.unlink()

    wrapped = 0
    for cpp in sorted(ovl_dir.glob("*.cpp")):
        if cpp.name == f"register_{ns}.cpp":
            continue
        txt = cpp.read_text(encoding="utf-8")
        txt = txt.replace('#include <ps2_recompiled_functions.h>', f'#include "{ns}_functions.h"')
        txt = txt.replace('#include "ps2_recompiled_functions.h"', f'#include "{ns}_functions.h"')
        txt = txt.replace('#include <ps2_recompiled_stubs.h>', f'#include "{ns}_stubs.h"')
        txt = txt.replace('#include "ps2_recompiled_stubs.h"', f'#include "{ns}_stubs.h"')

        m = re.search(r"(?m)^void\s+", txt)
        if m:
            idx = m.start()
            txt = txt[:idx] + f"namespace {ns} {{\n\n" + txt[idx:] + f"\n}} // namespace {ns}\n"
        cpp.write_text(txt, encoding="utf-8")
        wrapped += 1
    print(f"[ns-wrap] {ns}: wrapped {wrapped} .cpp files, {len(assigns)} table entries for '{mwo3_name}'")


def load_profile(game: str) -> dict:
    path = PROFILES_DIR / f"{game}.json"
    if not path.exists():
        raise FileNotFoundError(f"Profile not found for game '{game}': {path}")
    return json.loads(path.read_text(encoding="utf-8"))


def normalize_lang(raw: str) -> str:
    key = raw.strip().lower()
    if key not in LANG_ALIASES:
        raise ValueError(
            f"Unsupported PAL language '{raw}'. Expected E|F|G|I|S (or en|fr|de|it|es)."
        )
    return LANG_ALIASES[key]


def resolve_lang_config(prof: dict, lang: str) -> dict:
    """
    Resolve ELF name, overlay PRG directory, and output paths for a PAL language.
    Default 'E' (English) preserves 100% identical paths to the base JSON profile.
    Non-English languages ('F', 'G', 'I', 'S') map:
      - HACK.0<n>E -> HACK.0<n><L>
      - PRG_PR     -> PRG_PR<L>
      - output     -> build/pal_elfs/<game>_<l>, config/pal/<game>_<l>, generated/pal/<game>_<l>
    """
    code = normalize_lang(lang)
    game = prof["game"]
    base_elf_e = prof["base_elf"]
    prg_e = prof.get("prg_subdir", "PRG_PR")

    if code == "E":
        return {
            "lang": "E",
            "lang_name": LANG_NAMES["E"],
            "base_elf": base_elf_e,
            "prg_subdir": prg_e,
            "elf_out_dir": ROOT / prof["elf_out_dir"],
            "cfg_dir": ROOT / prof["cfg_dir"],
            "gen_dir": ROOT / prof["gen_dir"],
        }

    if not base_elf_e.endswith("E"):
        raise ValueError(f"Expected English base_elf ending in 'E', got '{base_elf_e}'")
    slug = f"{game}_{code.lower()}"
    return {
        "lang": code,
        "lang_name": LANG_NAMES[code],
        "base_elf": base_elf_e[:-1] + code,
        "prg_subdir": f"{prg_e}{code}",
        "elf_out_dir": ROOT / "build" / "pal_elfs" / slug,
        "cfg_dir": ROOT / "config" / "pal" / slug,
        "gen_dir": ROOT / "generated" / "pal" / slug,
    }


_HOOK_BASE_ADDR_FIELDS = (
    "perspProjAddr", "analogStickAddr",
    "sifFreeSysMemoryAddr", "sifFreeIopHeapAddr",
    "adddf3Addr", "subdf3Addr", "fixunsdfdiAddr", "fixunssfdiAddr",
    "viewSetViewportAddr", "viewSetOffsetAddr", "spriteMakePacketAddr",
)
_HOOK_BASE_RANGE_ENDS = (
    ("viewSetViewportAddr", "viewSetViewportEnd"),
    ("viewSetOffsetAddr", "viewSetOffsetEnd"),
    ("spriteMakePacketAddr", "spriteMakePacketEnd"),
)
_HOOK_BASE_RA_FIELDS = (
    "spriteDrawWrapperRa", "damageSpriteWrapperRa",
)
_HOOK_GCMN_ADDR_FIELDS = (
    "worldToScreenVisAddr", "worldToScreenAddr",
    "damageNumbersAddr", "speechBubbleDrawAddr",
)
_HOOK_GCMN_RANGE_ENDS = (
    ("worldToScreenVisAddr", "worldToScreenVisEnd"),
    ("worldToScreenAddr", "worldToScreenEnd"),
)
_HOOK_GCMN_RA_FIELDS = (
    "menuDimmerGrandParentRa", "fieldSmokeOverlayGrandParentRa",
    "damageSpriteDirectRa", "damageSpriteWrapperParentRa",
    "hpBarWorldToScreenRa", "hpBarFillDrawRa", "hpBarBgDrawRa",
    "targetReticleVisRa",
    "targetReticleCornerRas[0]", "targetReticleCornerRas[1]",
    "targetReticleCornerRas[2]", "targetReticleCornerRas[3]",
    "targetTagDrawRa", "targetBigDiamondDrawRa", "targetSmallDiamondDrawRa",
    "enemyTagTextDirectRa", "enemyTagBoxDrawRa",
)
_HOOK_BASE_ORIG_MAP = (
    ("origPerspProj", "perspProjAddr"),
    ("origViewSetViewport", "viewSetViewportAddr"),
    ("origViewSetOffset", "viewSetOffsetAddr"),
    ("origSpriteMakePacket", "spriteMakePacketAddr"),
)
_HOOK_GCMN_ORIG_MAP = (
    ("origWorldToScreenVis", "worldToScreenVisAddr"),
    ("origWorldToScreen", "worldToScreenAddr"),
    ("origDamageNumbers", "damageNumbersAddr"),
    ("origSpeechBubbleDraw", "speechBubbleDrawAddr"),
)


def _extract_virtual_width_addr(base_info: dict, sv_va: int) -> int | None:
    """Locate the 512.0f virtual-width global loaded via LUI+LWC1 inside ccView::SetViewport."""
    lui: dict[int, tuple[int, int]] = {}
    img = base_info["img"]
    base_va = base_info["base_va"]
    for k in range(0, 80):
        va = sv_va + k * 4
        if va + 4 > base_info["text_end"]:
            break
        w = struct.unpack_from("<I", img, va - base_va)[0]
        op = w >> 26
        rs, rt = (w >> 21) & 31, (w >> 16) & 31
        imm = w & 0xFFFF
        simm = imm - 0x10000 if imm >= 0x8000 else imm
        if op == 15:
            lui[rt] = (imm << 16, va)
        elif op == 49 and rs in lui and va - lui[rs][1] <= 32:
            addr = (lui[rs][0] + simm) & 0xFFFFFFFF
            if base_info["text_end"] <= addr < base_info["file_end"]:
                fval = struct.unpack_from("<f", img, addr - base_va)[0]
                if abs(fval - 512.0) < 0.01:
                    return addr
        if w == 0x03E00008 and k > 10:
            break
    return None


def _extract_sprite_layer_gp_offset(base_info: dict, sp_va: int) -> int | None:
    """Locate the signed $gp offset loaded into $s3 ($19) inside ccSprite::MakePacket."""
    img = base_info["img"]
    base_va = base_info["base_va"]
    for k in range(0, 40):
        va = sp_va + k * 4
        if va + 4 > base_info["text_end"]:
            break
        w = struct.unpack_from("<I", img, va - base_va)[0]
        op = w >> 26
        rs, rt = (w >> 21) & 31, (w >> 16) & 31
        if op == 35 and rs == 28 and rt == 19:
            imm = w & 0xFFFF
            return imm - 0x10000 if imm >= 0x8000 else imm
    return None


def match_lang_hooks(prof: dict, game_dir: Path, eng_base: dict, lang_base: dict,
                     tgt_base_words: list[int], tgt_base_masked: list[int],
                     lang_ovl_mws: dict[str, dict], lang_code: str) -> tuple[dict, dict]:
    """
    Relocate all CyberConnect2 engine hook addresses, virtualWidthAddr, spriteLayerGpOffset,
    and gcmn.prg overlay hooks/call-site RAs from src/games/<game>_hooks.cpp onto a
    non-English PAL executable (F/G/I/S).
    """
    import find_pal_symbols as fps

    game = prof["game"]
    hooks_src = ROOT / "src" / "games" / f"{game}_hooks.cpp"
    if not hooks_src.is_file():
        raise FileNotFoundError(f"English hooks template not found: {hooks_src}")
    hooks_txt = hooks_src.read_text(encoding="utf-8")

    eng_fields: dict[str, int] = {}
    for m in re.finditer(r"cfg\.([A-Za-z0-9_]+(?:\[\d+\])?)\s*=\s*(-?0x[0-9a-fA-F]+)u?;", hooks_txt):
        eng_fields[m.group(1)] = int(m.group(2), 16)

    eng_prg_subdir = prof.get("prg_subdir", "PRG_PR")
    eng_gcmn = parse_mwo3(game_dir / eng_prg_subdir / "GCMN.PRG")
    tgt_gcmn = lang_ovl_mws["ovl_gcmn"]
    eng_gcmn_end = eng_gcmn["load"] + 0x40 + eng_gcmn["text_sz"]
    tgt_gcmn_words = list(struct.unpack_from(f"<{tgt_gcmn['text_sz'] // 4}I", tgt_gcmn["data"], 0x40))
    tgt_gcmn_masked = fps.mask_stream(tgt_gcmn_words)
    gcmn_load_delta = tgt_gcmn["load"] - eng_gcmn["load"]

    def match_func(src_buf: bytes, src_base_va: int, src_va: int, src_text_end: int,
                   dst_words: list[int], dst_masked: list[int], dst_va0: int,
                   hint_delta: int = 0, max_insns: int = 24) -> tuple[int | None, float]:
        wlist = fps.extract_func_words(src_buf, src_base_va, src_va, src_text_end, max_insns=max_insns)
        hits = fps.find_signature_matches(
            wlist, dst_words, dst_va0, min_ratio=1.0, hint_va=src_va + hint_delta, dst_masked=dst_masked
        )
        if not hits:
            hits = fps.find_signature_matches(
                wlist, dst_words, dst_va0, min_ratio=0.75, hint_va=src_va + hint_delta, dst_masked=dst_masked
            )
        if not hits:
            return None, 0.0
        return hits[0][0], hits[0][1]

    def match_ra(src_buf: bytes, src_base_va: int, src_ra: int,
                 dst_words: list[int], dst_masked: list[int], dst_va0: int,
                 hint_delta: int = 0) -> tuple[int | None, float]:
        win_start = src_ra - 24
        wlist = [struct.unpack_from("<I", src_buf, (win_start + k * 4) - src_base_va)[0] for k in range(12)]
        hits = fps.find_signature_matches(
            wlist, dst_words, dst_va0, min_ratio=1.0, hint_va=win_start + hint_delta, dst_masked=dst_masked
        )
        if not hits:
            hits = fps.find_signature_matches(
                wlist, dst_words, dst_va0, min_ratio=0.75, hint_va=win_start + hint_delta, dst_masked=dst_masked
            )
        if not hits:
            return None, 0.0
        return hits[0][0] + 24, hits[0][1]

    reloc: dict[str, int] = {}
    hook_details: list[dict] = []
    missed_hooks: list[str] = []
    exact_cnt = 0
    fuzzy_cnt = 0

    def record(field: str, eng_val: int, tgt_val: int | None, score: float, signed: bool = False):
        nonlocal exact_cnt, fuzzy_cnt
        if tgt_val is None:
            missed_hooks.append(field)
            return
        if score == 1.0:
            exact_cnt += 1
        else:
            fuzzy_cnt += 1
        reloc[field] = tgt_val
        fmt = (lambda v: f"{v:+#x}") if signed else (lambda v: f"0x{v:08X}")
        hook_details.append({
            "field": field,
            "english": fmt(eng_val),
            "target": fmt(tgt_val),
            "delta": tgt_val - eng_val,
            "score": round(score, 4),
        })

    for field in _HOOK_BASE_ADDR_FIELDS:
        va = eng_fields.get(field, 0)
        if va == 0:
            reloc[field] = 0
            continue
        tgt, sc = match_func(
            eng_base["img"], eng_base["base_va"], va, eng_base["text_end"],
            tgt_base_words, tgt_base_masked, lang_base["base_va"],
        )
        record(field, va, tgt, sc)

    for start_f, end_f in _HOOK_BASE_RANGE_ENDS:
        eng_s = eng_fields.get(start_f, 0)
        eng_e = eng_fields.get(end_f, 0)
        if eng_s == 0 or eng_e == 0:
            reloc[end_f] = 0
            continue
        if start_f in reloc and reloc[start_f] != 0:
            reloc[end_f] = reloc[start_f] + (eng_e - eng_s)

    for field in _HOOK_BASE_RA_FIELDS:
        ra = eng_fields.get(field, 0)
        if ra == 0:
            reloc[field] = 0
            continue
        tgt, sc = match_ra(
            eng_base["img"], eng_base["base_va"], ra,
            tgt_base_words, tgt_base_masked, lang_base["base_va"],
        )
        record(field, ra, tgt, sc)

    if "virtualWidthAddr" in eng_fields:
        sv_tgt = reloc.get("viewSetViewportAddr")
        vw = _extract_virtual_width_addr(lang_base, sv_tgt) if sv_tgt else None
        record("virtualWidthAddr", eng_fields["virtualWidthAddr"], vw, 1.0 if vw is not None else 0.0)

    if "spriteLayerGpOffset" in eng_fields:
        sp_tgt = reloc.get("spriteMakePacketAddr")
        gp_off = _extract_sprite_layer_gp_offset(lang_base, sp_tgt) if sp_tgt else None
        record("spriteLayerGpOffset", eng_fields["spriteLayerGpOffset"], gp_off, 1.0 if gp_off is not None else 0.0, signed=True)

    for field in _HOOK_GCMN_ADDR_FIELDS:
        va = eng_fields.get(field, 0)
        if va == 0:
            reloc[field] = 0
            continue
        tgt, sc = match_func(
            eng_gcmn["data"], eng_gcmn["load"], va, eng_gcmn_end,
            tgt_gcmn_words, tgt_gcmn_masked, tgt_gcmn["load"] + 0x40,
            hint_delta=gcmn_load_delta,
        )
        record(field, va, tgt, sc)

    for start_f, end_f in _HOOK_GCMN_RANGE_ENDS:
        eng_s = eng_fields.get(start_f, 0)
        eng_e = eng_fields.get(end_f, 0)
        if eng_s == 0 or eng_e == 0:
            reloc[end_f] = 0
            continue
        if start_f in reloc and reloc[start_f] != 0:
            reloc[end_f] = reloc[start_f] + (eng_e - eng_s)

    for field in _HOOK_GCMN_RA_FIELDS:
        ra = eng_fields.get(field, 0)
        if ra == 0:
            reloc[field] = 0
            continue
        tgt, sc = match_ra(
            eng_gcmn["data"], eng_gcmn["load"], ra,
            tgt_gcmn_words, tgt_gcmn_masked, tgt_gcmn["load"] + 0x40,
            hint_delta=gcmn_load_delta,
        )
        record(field, ra, tgt, sc)

    total_hooks = exact_cnt + fuzzy_cnt + len(missed_hooks)
    vw_str = f"0x{reloc['virtualWidthAddr']:08X}" if "virtualWidthAddr" in reloc else "MISS"
    gp_str = f"{reloc['spriteLayerGpOffset']:+#x}" if "spriteLayerGpOffset" in reloc else "MISS"
    print(
        f"[lang:{lang_code}] CyberConnect2 hooks matched: {exact_cnt + fuzzy_cnt}/{total_hooks} "
        f"(exact={exact_cnt}, fuzzy={fuzzy_cnt}, missed={len(missed_hooks)}; "
        f"virtualWidth={vw_str}, spriteLayerGpOffset={gp_str}, gcmnLoadDelta={gcmn_load_delta:+#x})"
    )
    if missed_hooks:
        raise RuntimeError(
            f"Failed to relocate CyberConnect2 hooks for {game} (--lang {lang_code}): {missed_hooks}"
        )

    hook_report = {
        "hooks_matched": exact_cnt + fuzzy_cnt,
        "hooks_total": total_hooks,
        "hooks_exact": exact_cnt,
        "hooks_fuzzy": fuzzy_cnt,
        "hooks_missed": missed_hooks,
        "gcmn_load_english": f"0x{eng_gcmn['load']:08X}",
        "gcmn_load_target": f"0x{tgt_gcmn['load']:08X}",
        "gcmn_load_delta": gcmn_load_delta,
        "hook_matches": hook_details,
    }
    return reloc, hook_report


def _parse_table_symbols(reg_cpp: Path, table_var: str, base_var: str) -> tuple[int, dict[int, str]]:
    txt = reg_cpp.read_text(encoding="utf-8")
    m_base = re.search(rf"{base_var}\s*=\s*(0x[0-9a-fA-F]+)u;", txt)
    if not m_base:
        raise RuntimeError(f"Could not parse {base_var} from {reg_cpp}")
    tbase = int(m_base.group(1), 16)
    slots: dict[int, str] = {}
    for m in re.finditer(rf"{table_var}\[(\d+)\]\s*=\s*([A-Za-z0-9_]+);", txt):
        slots[int(m.group(1))] = m.group(2)
    return tbase, slots


def emit_lang_hooks_cpp(game: str, lang_code: str, base_elf_name: str, gen_dir: Path, hook_reloc: dict[str, int]) -> Path:
    """
    Emit a language-relocated `<game>_hooks.cpp` inside `gen_dir` by adapting
    `src/games/<game>_hooks.cpp` with exact relocated addresses and the exact
    recompiled C++ symbol names present in `register_functions.cpp` & `register_ovl_gcmn.cpp`.
    """
    src_path = ROOT / "src" / "games" / f"{game}_hooks.cpp"
    txt = src_path.read_text(encoding="utf-8")

    base_tbase, base_slots = _parse_table_symbols(
        gen_dir / "base" / "register_functions.cpp",
        "g_ps2RecompiledFunctionTable",
        "g_ps2RecompiledFunctionTableBase",
    )
    gcmn_tbase, gcmn_slots = _parse_table_symbols(
        gen_dir / "ovl_gcmn" / "register_ovl_gcmn.cpp",
        "g_table",
        "kTableBase",
    )

    def resolve_sym(va: int, tbase: int, slots: dict[int, str], label: str) -> str:
        slot = (va - tbase) // 4
        sym = slots.get(slot)
        if not sym:
            raise RuntimeError(
                f"No generated function symbol registered at 0x{va:08X} (slot {slot}) for {label} ({game} --lang {lang_code})"
            )
        return sym

    base_orig_syms: dict[str, str] = {}
    base_decls: list[str] = []
    for orig_field, addr_field in _HOOK_BASE_ORIG_MAP:
        va = hook_reloc.get(addr_field, 0)
        if va == 0:
            continue
        sym = resolve_sym(va, base_tbase, base_slots, orig_field)
        base_orig_syms[orig_field] = sym
        if sym not in base_decls:
            base_decls.append(sym)

    gcmn_orig_syms: dict[str, str] = {}
    gcmn_decls: list[str] = []
    for orig_field, addr_field in _HOOK_GCMN_ORIG_MAP:
        va = hook_reloc.get(addr_field, 0)
        if va == 0:
            continue
        sym = resolve_sym(va, gcmn_tbase, gcmn_slots, orig_field)
        gcmn_orig_syms[orig_field] = sym
        if sym not in gcmn_decls:
            gcmn_decls.append(sym)

    # Replace base extern sub_* block and ovl_gcmn namespace block
    base_decl_block = "\n".join(
        f"extern void {sym}(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);"
        for sym in base_decls
    )
    gcmn_decl_block = "namespace ovl_gcmn\n{\n" + "\n".join(
        f"    extern void {sym}(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);"
        for sym in gcmn_decls
    ) + "\n}"

    txt, n_base = re.subn(
        r"(?ms)^extern void sub_[A-Za-z0-9_]+\(uint8_t \*rdram, R5900Context \*ctx, PS2Runtime \*runtime\);(?:\r?\nextern void sub_[A-Za-z0-9_]+\(uint8_t \*rdram, R5900Context \*ctx, PS2Runtime \*runtime\);)*",
        base_decl_block,
        txt,
        count=1,
    )
    if n_base != 1:
        raise RuntimeError(f"Failed to replace base extern declarations in {src_path}")

    txt, n_gcmn = re.subn(
        r"(?ms)^namespace ovl_gcmn\s*\{.*?\}",
        gcmn_decl_block,
        txt,
        count=1,
    )
    if n_gcmn != 1:
        raise RuntimeError(f"Failed to replace ovl_gcmn extern declarations in {src_path}")

    # Replace relocated numeric cfg.* fields
    for field, val in hook_reloc.items():
        esc_field = re.escape(field)
        if field == "spriteLayerGpOffset":
            rep = f"cfg.{field} = {val:+#x};"
        elif val == 0:
            rep = f"cfg.{field} = 0u;"
        else:
            rep = f"cfg.{field} = 0x{val:08X}u;"
        txt, n_sub = re.subn(
            rf"cfg\.{esc_field}\s*=\s*-?0x[0-9a-fA-F]+u?;",
            rep,
            txt,
            count=1,
        )
        if n_sub == 0 and val != 0:
            raise RuntimeError(f"Failed to replace cfg.{field} in {src_path}")

    # Replace relocated cfg.orig* function pointers
    for orig_field, sym in base_orig_syms.items():
        txt, n_sub = re.subn(
            rf"cfg\.{re.escape(orig_field)}\s*=\s*&[A-Za-z0-9_:]+;",
            f"cfg.{orig_field} = &{sym};",
            txt,
            count=1,
        )
        if n_sub != 1:
            raise RuntimeError(f"Failed to replace cfg.{orig_field} in {src_path}")

    for orig_field, sym in gcmn_orig_syms.items():
        txt, n_sub = re.subn(
            rf"cfg\.{re.escape(orig_field)}\s*=\s*&ovl_gcmn::[A-Za-z0-9_]+;",
            f"cfg.{orig_field} = &ovl_gcmn::{sym};",
            txt,
            count=1,
        )
        if n_sub != 1:
            raise RuntimeError(f"Failed to replace cfg.{orig_field} in {src_path}")

    banner = (
        f"// Auto-generated PAL ({LANG_NAMES[lang_code]} / {lang_code}) relocated hooks for {game.upper()} ({base_elf_name})\n"
        f"// Source template: src/games/{game}_hooks.cpp\n"
    )
    out_path = gen_dir / f"{game}_hooks.cpp"
    out_path.write_text(banner + txt, encoding="utf-8")
    print(f"[hooks] Wrote relocated {LANG_NAMES[lang_code]} hooks -> {out_path}")
    return out_path


def match_lang_profile_symbols(prof: dict, game_dir: Path, lang_base: dict,
                               lang_ovl_mws: dict[str, dict], lang_code: str) -> tuple[dict, dict, dict]:
    """
    Run automatic relocation-invariant symbol matching from the game's English PAL
    profile onto a non-English PAL executable (F/G/I/S) via find_pal_symbols.py.

    Returns (adapted_profile_overrides, hook_relocations, symbol_report).
    """
    import find_pal_symbols as fps  # lazy import to avoid circular top-level import

    eng_base_path = game_dir / prof["base_elf"]
    eng_base = inspect_base_elf(eng_base_path)
    tgt_base_words = list(
        struct.unpack_from(f"<{(lang_base['text_end'] - lang_base['base_va']) // 4}I", lang_base["img"], 0)
    )
    tgt_base_masked = fps.mask_stream(tgt_base_words)

    def match_base_va(src_va: int, max_insns: int = 20, fuzzy_min: float = 0.75) -> tuple[int | None, float]:
        wlist = fps.extract_func_words(eng_base["img"], eng_base["base_va"], src_va, eng_base["text_end"], max_insns=max_insns)
        hits = fps.find_signature_matches(
            wlist, tgt_base_words, lang_base["base_va"], min_ratio=1.0, hint_va=src_va, dst_masked=tgt_base_masked
        )
        if not hits:
            hits = fps.find_signature_matches(
                wlist, tgt_base_words, lang_base["base_va"], min_ratio=fuzzy_min, hint_va=src_va, dst_masked=tgt_base_masked
            )
        if not hits:
            return None, 0.0
        return hits[0][0], hits[0][1]

    matched_stubs: list[list[str]] = []
    exact_cnt = 0
    fuzzy_cnt = 0
    missed_stubs: list[dict] = []
    stub_details: list[dict] = []

    for addr_s, name in prof.get("verified_extra_stubs", []):
        src_va = parse_hex_int(addr_s)
        tgt_va, score = match_base_va(src_va, max_insns=20, fuzzy_min=0.75)
        if tgt_va is not None:
            if score == 1.0:
                exact_cnt += 1
            else:
                fuzzy_cnt += 1
            matched_stubs.append([f"0x{tgt_va:08X}", name])
            stub_details.append({
                "name": name,
                "english_va": f"0x{src_va:08X}",
                "target_va": f"0x{tgt_va:08X}",
                "delta": tgt_va - src_va,
                "score": round(score, 4),
            })
        else:
            missed_stubs.append({"name": name, "english_va": f"0x{src_va:08X}"})

    # Remap exclude_stubs / extra_entry_points / skip if present
    remapped_exclude: list[str] = []
    for addr_s in prof.get("exclude_stubs", []):
        tgt_va, _ = match_base_va(parse_hex_int(addr_s))
        if tgt_va is not None:
            remapped_exclude.append(f"0x{tgt_va:08X}")

    remapped_extra_eps: list[list[str]] = []
    for ep in prof.get("extra_entry_points", []):
        if isinstance(ep, list):
            src_va, n = parse_hex_int(ep[0]), ep[1]
        elif "@" in ep:
            n, a = ep.split("@")
            src_va = parse_hex_int(a)
        else:
            src_va = parse_hex_int(ep)
            n = f"sub_{src_va:08X}"
        tgt_va, _ = match_base_va(src_va)
        if tgt_va is not None:
            remapped_extra_eps.append([f"0x{tgt_va:08X}", n])

    remapped_skip: list[str] = []
    for sk in prof.get("skip", []):
        if "@" in sk:
            n, a = sk.split("@")
            tgt_va, _ = match_base_va(parse_hex_int(a))
            if tgt_va is not None:
                remapped_skip.append(f"{n}@0x{tgt_va:08X}")
        else:
            remapped_skip.append(sk)

    # Remap overlay_extra_entry_points per overlay
    eng_prg_subdir = prof.get("prg_subdir", "PRG_PR")
    remapped_ovl_eps: dict[str, list[list[str]]] = {}
    for ns, ep_list in prof.get("overlay_extra_entry_points", {}).items():
        if not ep_list or ns not in lang_ovl_mws:
            continue
        prg_name = next((it["prg"] for it in prof["overlays"] if it["ns"] == ns), None)
        if not prg_name:
            continue
        eng_mw = parse_mwo3(game_dir / eng_prg_subdir / prg_name)
        tgt_mw = lang_ovl_mws[ns]
        tgt_ovl_words = list(struct.unpack_from(f"<{tgt_mw['text_sz'] // 4}I", tgt_mw["data"], 0x40))
        eng_ovl_end = eng_mw["load"] + 0x40 + eng_mw["text_sz"]
        delta_hint = tgt_mw["load"] - eng_mw["load"]
        mapped: list[list[str]] = []
        for ep in ep_list:
            if isinstance(ep, list):
                src_va, n = parse_hex_int(ep[0]), ep[1]
            elif "@" in ep:
                n, a = ep.split("@")
                src_va = parse_hex_int(a)
            else:
                src_va = parse_hex_int(ep)
                n = f"sub_{src_va:08X}"
            wlist = fps.extract_func_words(eng_mw["data"], eng_mw["load"], src_va, eng_ovl_end, max_insns=20)
            hits = fps.find_signature_matches(wlist, tgt_ovl_words, tgt_mw["load"] + 0x40,
                                              min_ratio=1.0, hint_va=src_va + delta_hint)
            if not hits:
                hits = fps.find_signature_matches(wlist, tgt_ovl_words, tgt_mw["load"] + 0x40,
                                                  min_ratio=0.75, hint_va=src_va + delta_hint)
            if hits:
                mapped.append([f"0x{hits[0][0]:08X}", n])
        if mapped:
            remapped_ovl_eps[ns] = mapped

    print(
        f"[lang:{lang_code}] Relocation-invariant symbol match via find_pal_symbols.py: "
        f"stubs={len(matched_stubs)}/{len(prof.get('verified_extra_stubs', []))} "
        f"(exact={exact_cnt}, fuzzy={fuzzy_cnt}, missed={len(missed_stubs)})"
    )
    if missed_stubs:
        print(f"  [warn] Missed stubs: {[m['name'] for m in missed_stubs]}")

    hook_reloc, hook_report = match_lang_hooks(
        prof, game_dir, eng_base, lang_base, tgt_base_words, tgt_base_masked, lang_ovl_mws, lang_code
    )

    overrides = {
        "verified_extra_stubs": matched_stubs,
        "exclude_stubs": remapped_exclude,
        "extra_entry_points": remapped_extra_eps,
        "overlay_extra_entry_points": remapped_ovl_eps,
        "skip": remapped_skip,
    }
    report = {
        "game": prof["game"],
        "lang": lang_code,
        "lang_name": LANG_NAMES[lang_code],
        "english_base_elf": prof["base_elf"],
        "target_base_elf": prof["base_elf"][:-1] + lang_code,
        "stubs_matched": len(matched_stubs),
        "stubs_total": len(prof.get("verified_extra_stubs", [])),
        "stubs_exact": exact_cnt,
        "stubs_fuzzy": fuzzy_cnt,
        "stubs_missed": missed_stubs,
        "stub_matches": stub_details,
        **hook_report,
    }
    return overrides, hook_reloc, report


def run_game_pipeline(game: str, analyze_only: bool = False, lang: str = "E", dry_run: bool = False):
    prof = load_profile(game)
    lcfg = resolve_lang_config(prof, lang)
    lang_code = lcfg["lang"]
    game_dir = ROOT / prof["game_dir"]
    base_elf_name = lcfg["base_elf"]
    elf_out_dir = lcfg["elf_out_dir"]
    cfg_dir = lcfg["cfg_dir"]
    gen_dir = lcfg["gen_dir"]
    prg_subdir = lcfg["prg_subdir"]

    print(f"\n======================================================================")
    print(f"  Building PAL pipeline: {prof['title']} [{lcfg['lang_name']} ({lang_code})] ({prof['disc_id']} / {base_elf_name})")
    print(f"======================================================================")

    # 1. Locate & inspect base ELF + overlays
    base_path = game_dir / base_elf_name
    if not base_path.is_file():
        raise FileNotFoundError(f"Base ELF not found for {game} (--lang {lang_code}): {base_path}")
    base_info = inspect_base_elf(base_path)
    print(
        f"[base] {base_elf_name}: text=[0x{base_info['base_va']:08X}..0x{base_info['text_end']:08X}) "
        f"init=[0x{base_info['init_start']:08X}..0x{base_info['init_end']:08X}) "
        f"ctors={len(base_info['ctors'])} ovl=[0x{base_info['ovl_lo']:08X}..0x{base_info['ovl_hi']:08X}) "
        f"iSuspendThread={hex(base_info['isuspend_wrap_va']) if base_info['isuspend_wrap_va'] else None}"
        f"->{hex(base_info['sys38_va']) if base_info['sys38_va'] else None}"
    )

    ovl_mws: dict[str, dict] = {}
    for item in prof["overlays"]:
        ns = item["ns"]
        prg_path = game_dir / prg_subdir / item["prg"]
        if not prg_path.is_file():
            raise FileNotFoundError(f"Overlay not found for {game} (--lang {lang_code}): {prg_path}")
        mw = parse_mwo3(prg_path)
        ovl_mws[ns] = mw
        print(
            f"[ovl ] {prg_subdir}/{item['prg']} ({ns}): mwo3={mw['name']!r} "
            f"load=0x{mw['load']:08X} text=0x{mw['text_sz']:X} data=0x{mw['data_sz']:X} "
            f"bss=0x{mw['bss_sz']:X} ctors={len(mw['ctors'])}"
        )

    # For non-English PAL languages, automatically relocate stubs, extra EPs, & CyberConnect2 hooks
    active_prof = dict(prof)
    lang_report: dict | None = None
    hook_reloc: dict[str, int] | None = None
    if lang_code != "E":
        overrides, hook_reloc, lang_report = match_lang_profile_symbols(prof, game_dir, base_info, ovl_mws, lang_code)
        active_prof.update(overrides)

    if dry_run:
        print(f"[dry-run] Resolved paths for {game} (--lang {lang_code}):")
        print(f"          base_elf    : {base_path}")
        print(f"          prg_subdir  : {game_dir / prg_subdir}")
        print(f"          elf_out_dir : {elf_out_dir}")
        print(f"          cfg_dir     : {cfg_dir}")
        print(f"          gen_dir     : {gen_dir}")
        print(f"\n=== [{game.upper()} / {lang_code}] DRY-RUN COMPLETE (no files written) ===")
        return

    elf_out_dir.mkdir(parents=True, exist_ok=True)
    cfg_dir.mkdir(parents=True, exist_ok=True)
    if not analyze_only:
        gen_dir.mkdir(parents=True, exist_ok=True)

    if lang_report is not None:
        rep_path = cfg_dir / "lang_symbol_matches.json"
        rep_path.write_text(json.dumps(lang_report, indent=2) + "\n", encoding="utf-8")
        print(f"[lang:{lang_code}] Wrote symbol match report -> {rep_path}")

    base_elf = build_base_recomp_elf(base_info, base_elf_name, elf_out_dir)
    overlays = {}
    for ns, mw in ovl_mws.items():
        elf_path = build_overlay_elf(mw, f"{ns}.elf", elf_out_dir)
        overlays[ns] = (mw, elf_path)

    # 2. Run ps2_analyzer on base + all overlays
    base_an_toml = cfg_dir / f"{base_elf_name}.analyzer.toml"
    run_analyzer(base_elf, base_an_toml)
    for ns, (_mw, elf_path) in overlays.items():
        run_analyzer(elf_path, cfg_dir / f"{ns}.analyzer.toml")

    # 3. Curate base TOML
    base_an = tomllib.loads(base_an_toml.read_text(encoding="utf-8"))
    base_raw = base_info["raw"]
    base_va = base_info["base_va"]
    base_off = base_info["file_off"]
    text_end = base_info["text_end"]
    init_start = base_info["init_start"]
    init_end = base_info["init_end"]
    text_len = text_end - base_va

    stubs_by_addr: dict[int, str] = {}
    for s in base_an["general"].get("stubs", []):
        name, addr_s = s.split("@")
        addr = int(addr_s, 16)
        if base_va <= addr < text_end:
            if any(k in name for k in ("FsSigSema", "FsSemInit", "RpcGetFPacket", "RpcFreePacket", "SifCmdIntrHdlr")):
                continue
            stubs_by_addr[addr] = name

    for addr_s, name in active_prof.get("verified_extra_stubs", []):
        addr = parse_hex_int(addr_s)
        stubs_by_addr.setdefault(addr, name)

    for addr_s in active_prof.get("exclude_stubs", []):
        stubs_by_addr.pop(parse_hex_int(addr_s), None)

    base_stubs = [f"{name}@0x{addr:08X}" for addr, name in sorted(stubs_by_addr.items())]

    base_eps: dict[int, str] = {}
    for addr, name in stubs_by_addr.items():
        base_eps[addr] = name
    for ep in base_an["general"].get("entry_points", []):
        if "@" in ep:
            n, a = ep.split("@")
            va = int(a, 16)
            if (base_va <= va < text_end) or (init_start <= va < init_end):
                base_eps[va] = n
    for va in base_info["ctors"]:
        base_eps.setdefault(va, f"ctor_{va:08X}")
    if base_info["sys38_va"] is not None:
        base_eps.setdefault(base_info["sys38_va"], f"sub_{base_info['sys38_va']:08X}")
    if base_info["isuspend_wrap_va"] is not None:
        base_eps.setdefault(base_info["isuspend_wrap_va"], f"sub_{base_info['isuspend_wrap_va']:08X}")
    for ep in active_prof.get("extra_entry_points", []):
        if isinstance(ep, list):
            va, n = parse_hex_int(ep[0]), ep[1]
        elif "@" in ep:
            n, a = ep.split("@")
            va = parse_hex_int(a)
        else:
            va = parse_hex_int(ep)
            n = f"sub_{va:08X}"
        base_eps.setdefault(va, n)

    # All JAL/J targets from overlays into base .text
    for _ns, (mw, _) in overlays.items():
        ovl_to_base = scan_direct_jals(mw["data"], 0x40, 0x40 + mw["text_sz"], base_va, text_end)
        for va in ovl_to_base:
            if va not in stubs_by_addr:
                base_eps.setdefault(va, f"sub_{va:08X}")

    # Vtable/callback pointers from base .data into base .text
    base_data_ptrs = scan_data_code_pointers(
        base_raw, base_va, base_off, text_end, init_start,
        base_va, text_end, base_raw, base_va, base_off
    )
    for va in base_data_ptrs:
        if va not in stubs_by_addr:
            base_eps.setdefault(va, f"sub_{va:08X}")

    # Overlay .data pointers into base .text
    for _ns, (mw, _) in overlays.items():
        ovl_data_to_base = scan_data_code_pointers(
            mw["data"], mw["load"], 0, mw["load"] + 0x40 + mw["text_sz"], mw["load"] + len(mw["data"]),
            base_va, text_end, base_raw, base_va, base_off
        )
        for va in ovl_data_to_base:
            if va not in stubs_by_addr:
                base_eps.setdefault(va, f"sub_{va:08X}")

    # LUI+ADDIU/ORI code pointers from base .text and overlay .text into base .text
    base_lui_to_base = scan_lui_addiu_pointers(base_raw, base_off, base_off + text_len, base_va, text_end)
    for va in base_lui_to_base:
        if va not in stubs_by_addr and looks_like_mips_func_start(base_raw, base_va, base_off, va, base_va, text_end):
            base_eps.setdefault(va, f"sub_{va:08X}")
    for _ns, (mw, _) in overlays.items():
        ovl_lui_to_base = scan_lui_addiu_pointers(mw["data"], 0x40, 0x40 + mw["text_sz"], base_va, text_end)
        for va in ovl_lui_to_base:
            if va not in stubs_by_addr and looks_like_mips_func_start(base_raw, base_va, base_off, va, base_va, text_end):
                base_eps.setdefault(va, f"sub_{va:08X}")

    base_ep_list = [f"{name}@0x{addr:08X}" for addr, name in sorted(base_eps.items())]
    base_toml = cfg_dir / f"{base_elf_name}.toml"
    write_curated_toml(base_an_toml, base_toml, base_elf, gen_dir / "base", base_stubs, base_ep_list, active_prof.get("skip"))

    # Scan base direct JAL/J and LUI+ADDIU/ORI pointers into overlay slot
    ovl_lo = base_info["ovl_lo"]
    ovl_hi = base_info["ovl_hi"]
    base_to_ovl_jals = scan_direct_jals(base_raw, base_off, base_off + text_len, ovl_lo, ovl_hi)
    base_to_ovl_lui = scan_lui_addiu_pointers(base_raw, base_off, base_off + text_len, ovl_lo, ovl_hi)
    base_to_ovl_all = base_to_ovl_jals | base_to_ovl_lui

    # 4. Curate each overlay TOML
    ovl_tomls = {}
    ovl_extra_map = active_prof.get("overlay_extra_entry_points", {})
    for ns, (mw, elf_path) in overlays.items():
        an_path = cfg_dir / f"{ns}.analyzer.toml"
        an = tomllib.loads(an_path.read_text(encoding="utf-8"))
        load = mw["load"]
        text_start = load + 0x40
        ovl_text_end = text_start + mw["text_sz"]

        eps: dict[int, str] = {}
        eps[load + 0x80] = f"ovl_entry_{load+0x80:08X}"
        for c in mw["ctors"]:
            eps[c] = f"ovl_ctor_{c:08X}"

        for ep in an["general"].get("entry_points", []):
            if "@" in ep:
                _n, a = ep.split("@")
                va = int(a, 16)
                if text_start <= va < ovl_text_end:
                    eps.setdefault(va, f"sub_{va:08X}")

        for va in base_to_ovl_all:
            if looks_like_mips_func_start(mw["data"], load, 0, va, text_start, ovl_text_end):
                eps.setdefault(va, f"sub_{va:08X}")

        self_lui = scan_lui_addiu_pointers(mw["data"], 0x40, 0x40 + mw["text_sz"], text_start, ovl_text_end)
        for va in self_lui:
            if looks_like_mips_func_start(mw["data"], load, 0, va, text_start, ovl_text_end):
                eps.setdefault(va, f"sub_{va:08X}")

        data_ptrs = scan_data_code_pointers(
            mw["data"], load, 0, ovl_text_end, load + len(mw["data"]),
            text_start, ovl_text_end, mw["data"], load, 0
        )
        for va in data_ptrs:
            eps.setdefault(va, f"sub_{va:08X}")

        for va in scan_missed_functions(mw["data"], load, 0, text_start, ovl_text_end):
            eps.setdefault(va, f"sub_{va:08X}")

        for ep in ovl_extra_map.get(ns, []):
            if isinstance(ep, list):
                va, n = parse_hex_int(ep[0]), ep[1]
            elif "@" in ep:
                n, a = ep.split("@")
                va = parse_hex_int(a)
            else:
                va = parse_hex_int(ep)
                n = f"sub_{va:08X}"
            eps.setdefault(va, n)

        ep_list = [f"{name}@0x{addr:08X}" for addr, name in sorted(eps.items())]
        out_toml = cfg_dir / f"{ns}.toml"
        write_curated_toml(an_path, out_toml, elf_path, gen_dir / ns, [], ep_list)
        ovl_tomls[ns] = out_toml

    if analyze_only:
        print(f"\n=== [{game} / {lang_code}] ANALYZE-ONLY COMPLETE ===")
        return

    # 5. Run ps2_recomp on base + all overlays
    run_recomp(base_toml, gen_dir / "base")

    # Route libkernel iSuspendThread BIOS-bug workaround wrapper directly to atomic syscall -0x38
    # so EeScheduler suspends cleanly in ISR without SCPH-10000 deferral racing ResumeThread during PSS.
    base_reg = gen_dir / "base" / "register_functions.cpp"
    sys38_va = base_info["sys38_va"]
    wrap_va = base_info["isuspend_wrap_va"]
    if base_reg.exists() and sys38_va is not None and wrap_va is not None:
        reg_txt = base_reg.read_text(encoding="utf-8")
        m_tbase = re.search(r"g_ps2RecompiledFunctionTableBase\s*=\s*(0x[0-9a-fA-F]+)u;", reg_txt)
        tbase = int(m_tbase.group(1), 16) if m_tbase else base_info["entry"]
        slot_wrap = (wrap_va - tbase) // 4
        sys_sym = f"sub_{sys38_va:08X}_0x{sys38_va:x}"
        alias_line = f"        g_ps2RecompiledFunctionTable[{slot_wrap}] = {sys_sym}; // 0x{wrap_va:x} (iSuspendThread -> syscall -0x38)"
        slot_re = re.compile(rf"^[ \t]*g_ps2RecompiledFunctionTable\[{slot_wrap}\][^\r\n]*$", re.MULTILINE)
        if slot_re.search(reg_txt):
            reg_txt = slot_re.sub(alias_line, reg_txt, count=1)
        else:
            anchor = "        g_ps2RecompiledFunctionTable[0] ="
            if anchor in reg_txt:
                reg_txt = reg_txt.replace(anchor, alias_line + "\n" + anchor, 1)
        base_reg.write_text(reg_txt, encoding="utf-8")
        print(f"[patch] Aliased iSuspendThread wrapper 0x{wrap_va:08X} (slot {slot_wrap}) -> {sys_sym}")
    else:
        print(f"[warn] Could not apply iSuspendThread alias (sys38={sys38_va}, wrap={wrap_va})")

    for ns, (mw, _) in overlays.items():
        run_recomp(ovl_tomls[ns], gen_dir / ns)
        namespace_wrap_overlay(gen_dir / ns, ns, mw["name"], mw["load"])

    if lang_code != "E" and hook_reloc is not None:
        emit_lang_hooks_cpp(game, lang_code, base_elf_name, gen_dir, hook_reloc)

    print(f"\n=== [{game.upper()} / {lang_code}] ALL {1 + len(overlays)} MODULES RECOMPILED SUCCESSFULLY ===")


def main():
    parser = argparse.ArgumentParser(description="Multi-module static recompilation pipeline for .hack//IMOQ (Europe PAL)")
    parser.add_argument(
        "--game",
        default="infection",
        help="Target game: infection, mutation, outbreak, quarantine, or all (comma-separated allowed)",
    )
    parser.add_argument(
        "--lang",
        default="E",
        help="PAL language edition: E|F|G|I|S (case-insensitive; also accepts en|fr|de|it|es; default: E = English)",
    )
    parser.add_argument(
        "--analyze-only",
        action="store_true",
        help="Build ELFs, run ps2_analyzer, and write curated TOMLs without running ps2_recomp",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Locate & inspect base ELF + PRG overlays and run symbol matching without writing files",
    )
    args = parser.parse_args()
    lang_code = normalize_lang(args.lang)

    if args.game == "all":
        games = ["infection", "mutation", "outbreak", "quarantine"]
    else:
        games = [g.strip().lower() for g in args.game.split(",") if g.strip()]

    for g in games:
        run_game_pipeline(g, analyze_only=args.analyze_only, lang=lang_code, dry_run=args.dry_run)


if __name__ == "__main__":
    main()
