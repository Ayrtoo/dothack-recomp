#!/usr/bin/env python3
"""
PS2 Save Container Importer, Inspector & .hack//IMOQ PAL Converter.

Zero third-party dependencies (pure Python 3 stdlib).

Supported input container formats:
  - .psv        PS3 PS2 Virtual Memory Card export (magic b'\\x00VSP')
  - .zip        ZIP archive containing .psv/.psu/.max/.cbs/.sps/.xps or raw save files
  - .psu        EMS / uLaunchELF PSU archive (512-byte entries, 1024-byte aligned data)
  - .max        Action Replay Max Drive (magic b'Ps2PowerSave', Okumura LZARI)
  - .cbs        CodeBreaker PS2 save (magic b'CFU\\x00', RC4 + zlib)
  - .sps/.xps   SharkPort 2 / X-Port save (magic b'SharkPortSave')
  - <dir>       Extracted PS2 memory card save folder (e.g. mc0/BESLES-52237DOTHACK)

.hack//IMOQ PAL conversion:
  - Maps NTSC-U (BASLUS) / NTSC-J (BISLPS) / PAL (BESLES) Vols 1-4 to PAL BESLES-52xxxDOTHACK
  - Expands 34,096-byte (0x8530) NTSC-U Vol 1 dhdataXX saves to 36,228-byte (0x8D84) PAL format
    by appending the 2,132-byte (0x0854) ccSaveDataEx tail and recomputing 16-bit checksums
  - Ensures all 12 dhdata01..12 files and valid PAL icon.sys + iconX0..X2.icn exist
  - Supports inspecting every slot (Name, Level, GP, HP/SP, PlayTime, Data Flag, Parody Mode,
    Unlocked Root Towns bitmask, Checksum, File Size) and optional --set-data-flag patching
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import struct
import sys
import zipfile
import zlib
from dataclasses import dataclass, field
from pathlib import Path

# ---------------------------------------------------------------------------
# Constants: .hack//IMOQ Save Format & Region Mapping
# ---------------------------------------------------------------------------

DHDATA_NTSC_V1_SIZE = 34096   # 0x8530 (Vol 1 NTSC-U without ccSaveDataEx)
DHDATA_PAL_SIZE = 36228       # 0x8D84 (PAL Vol 1-4 & NTSC-U Vol 2-4 with ccSaveDataEx)
CC_SAVEDATA_EX_SIZE = DHDATA_PAL_SIZE - DHDATA_NTSC_V1_SIZE  # 2132 (0x0854)
HEADER_SIZE = 336             # 12 slots * 28 bytes
NUM_SLOTS = 12
SLOT_SIZE = 28

# Verified dhdataXX internal offsets (consistent across IMOQ Vols 1-4 NTSC-U & PAL)
OFF_PLAYER_NAME = 0x0000      # 24 bytes null-terminated ASCII
OFF_ROOT_TOWNS = 0x2234       # u8 bitmask: 0x01=Δ, 0x02=Θ, 0x04=Λ, 0x08=Σ, 0x10=Ω
OFF_KITE_STRUCT = 0x7488      # 18 chars * 0xDC (220 bytes)
OFF_KITE_LEVEL = 0x7496       # u16le (Kite + 0x0E)
OFF_KITE_EXP = 0x7498         # u32le (Kite + 0x10)
OFF_GP = 0x749C               # u32le (Kite + 0x14)
OFF_KITE_HP = 0x74AC          # u16le (Kite + 0x24)
OFF_KITE_SP = 0x74AE          # u16le (Kite + 0x26)
OFF_PLAYTIME = 0x8400         # i32le (frames @ 60fps NTSC / 50fps PAL)
OFF_DATA_FLAG = 0x842A        # u8 (0..4 clear flag)

ROOT_TOWN_BITS = [
    (0x01, "Δ", "Delta (Mac Anu)"),
    (0x02, "Θ", "Theta (Dun Loireag)"),
    (0x04, "Λ", "Lambda (Carmina Gadelica)"),
    (0x08, "Σ", "Sigma (Fort Ouph)"),
    (0x10, "Ω", "Omega (Lia Fail)"),
]

DATA_FLAG_LABELS = {
    0: "None",
    1: "Vol.1 Clear",
    2: "Vol.2 Clear",
    3: "Vol.3 Clear",
    4: "Vol.4 Clear",
}


@dataclass(frozen=True)
class GameMapping:
    volume: int
    title: str
    region: str
    pal_dir: str


GAME_ID_MAP: dict[str, GameMapping] = {
    # Vol 1: INFECTION
    "BASLUS-20267DOTHACK": GameMapping(1, ".hack//INFECTION (Vol. 1)", "NTSC-U", "BESLES-52237DOTHACK"),
    "BISLPS-25121DOTHACK": GameMapping(1, ".hack//INFECTION (Vol. 1)", "NTSC-J", "BESLES-52237DOTHACK"),
    "BESLES-52237DOTHACK": GameMapping(1, ".hack//INFECTION (Vol. 1)", "PAL",    "BESLES-52237DOTHACK"),
    # Vol 2: MUTATION
    "BASLUS-20562DOTHACK": GameMapping(2, ".hack//MUTATION (Vol. 2)",  "NTSC-U", "BESLES-52467DOTHACK"),
    "BISLPS-25143DOTHACK": GameMapping(2, ".hack//MUTATION (Vol. 2)",  "NTSC-J", "BESLES-52467DOTHACK"),
    "BESLES-52467DOTHACK": GameMapping(2, ".hack//MUTATION (Vol. 2)",  "PAL",    "BESLES-52467DOTHACK"),
    # Vol 3: OUTBREAK
    "BASLUS-20563DOTHACK": GameMapping(3, ".hack//OUTBREAK (Vol. 3)",  "NTSC-U", "BESLES-52469DOTHACK"),
    "BISLPS-25158DOTHACK": GameMapping(3, ".hack//OUTBREAK (Vol. 3)",  "NTSC-J", "BESLES-52469DOTHACK"),
    "BESLES-52469DOTHACK": GameMapping(3, ".hack//OUTBREAK (Vol. 3)",  "PAL",    "BESLES-52469DOTHACK"),
    # Vol 4: QUARANTINE
    "BASLUS-20564DOTHACK": GameMapping(4, ".hack//QUARANTINE (Vol. 4)", "NTSC-U", "BESLES-52468DOTHACK"),
    "BISLPS-25202DOTHACK": GameMapping(4, ".hack//QUARANTINE (Vol. 4)", "NTSC-J", "BESLES-52468DOTHACK"),
    "BESLES-52468DOTHACK": GameMapping(4, ".hack//QUARANTINE (Vol. 4)", "PAL",    "BESLES-52468DOTHACK"),
}

# Standard CodeBreaker PS2 initial RC4 permutation S-box (256 bytes)
CBS_RC4_SBOX = bytes([
    0x5F, 0x1F, 0x85, 0x6F, 0x31, 0xAA, 0x3B, 0x18,
    0x21, 0xB9, 0xCE, 0x1C, 0x07, 0x4C, 0x9C, 0xB4,
    0x81, 0xB8, 0xEF, 0x98, 0x59, 0xAE, 0xF9, 0x26,
    0xE3, 0x80, 0xA3, 0x29, 0x2D, 0x73, 0x51, 0x62,
    0x7C, 0x64, 0x46, 0xF4, 0x34, 0x1A, 0xF6, 0xE1,
    0xBA, 0x3A, 0x0D, 0x82, 0x79, 0x0A, 0x5C, 0x16,
    0x71, 0x49, 0x8E, 0xAC, 0x8C, 0x9F, 0x35, 0x19,
    0x45, 0x94, 0x3F, 0x56, 0x0C, 0x91, 0x00, 0x0B,
    0xD7, 0xB0, 0xDD, 0x39, 0x66, 0xA1, 0x76, 0x52,
    0x13, 0x57, 0xF3, 0xBB, 0x4E, 0xE5, 0xDC, 0xF0,
    0x65, 0x84, 0xB2, 0xD6, 0xDF, 0x15, 0x3C, 0x63,
    0x1D, 0x89, 0x14, 0xBD, 0xD2, 0x36, 0xFE, 0xB1,
    0xCA, 0x8B, 0xA4, 0xC6, 0x9E, 0x67, 0x47, 0x37,
    0x42, 0x6D, 0x6A, 0x03, 0x92, 0x70, 0x05, 0x7D,
    0x96, 0x2F, 0x40, 0x90, 0xC4, 0xF1, 0x3E, 0x3D,
    0x01, 0xF7, 0x68, 0x1E, 0xC3, 0xFC, 0x72, 0xB5,
    0x54, 0xCF, 0xE7, 0x41, 0xE4, 0x4D, 0x83, 0x55,
    0x12, 0x22, 0x09, 0x78, 0xFA, 0xDE, 0xA7, 0x06,
    0x08, 0x23, 0xBF, 0x0F, 0xCC, 0xC1, 0x97, 0x61,
    0xC5, 0x4A, 0xE6, 0xA0, 0x11, 0xC2, 0xEA, 0x74,
    0x02, 0x87, 0xD5, 0xD1, 0x9D, 0xB7, 0x7E, 0x38,
    0x60, 0x53, 0x95, 0x8D, 0x25, 0x77, 0x10, 0x5E,
    0x9B, 0x7F, 0xD8, 0x6E, 0xDA, 0xA2, 0x2E, 0x20,
    0x4F, 0xCD, 0x8F, 0xCB, 0xBE, 0x5A, 0xE0, 0xED,
    0x2C, 0x9A, 0xD4, 0xE2, 0xAF, 0xD0, 0xA9, 0xE8,
    0xAD, 0x7A, 0xBC, 0xA8, 0xF2, 0xEE, 0xEB, 0xF5,
    0xA6, 0x99, 0x28, 0x24, 0x6C, 0x2B, 0x75, 0x5D,
    0xF8, 0xD3, 0x86, 0x17, 0xFB, 0xC0, 0x7B, 0xB3,
    0x58, 0xDB, 0xC7, 0x4B, 0xFF, 0x04, 0x50, 0xE9,
    0x88, 0x69, 0xC9, 0x2A, 0xAB, 0xFD, 0x5B, 0x1B,
    0x8A, 0xD9, 0xEC, 0x27, 0x44, 0x0E, 0x33, 0xC8,
    0x6B, 0x93, 0x32, 0x48, 0xB6, 0x30, 0x43, 0xA5,
])


@dataclass
class SaveArchive:
    container_format: str
    source: str
    dir_name: str
    files: dict[str, bytes]
    notes: list[str] = field(default_factory=list)


# ---------------------------------------------------------------------------
# Low-level Helpers & Algorithms (LZARI, CodeBreaker RC4)
# ---------------------------------------------------------------------------

def _cstr(buf: bytes) -> str:
    return buf.split(b"\x00", 1)[0].decode("ascii", errors="replace").strip()


def unlzari(data: bytes) -> bytes:
    """
    Pure-Python decoder for Haruhiko Okumura's 1989 LZARI stream format
    used by Action Replay Max Drive (.max) containers.

    Input starts with a 4-byte little-endian uncompressed size (textsize),
    followed by the adaptive arithmetic + LZSS bitstream.
    """
    if len(data) < 4:
        raise ValueError("LZARI stream too short (< 4 bytes)")
    textsize = struct.unpack_from("<I", data, 0)[0]
    if textsize == 0:
        return b""

    N = 4096
    F = 60
    THRESHOLD = 2
    M = 15
    Q1 = 1 << M
    Q2 = 2 * Q1
    Q3 = 3 * Q1
    Q4 = 4 * Q1
    MAX_CUM = Q1 - 1
    N_CHAR = 256 - THRESHOLD + F
    N_MASK = N - 1

    # Bit reader state (MSB-first per byte, trailing 0-bits flush slack)
    pos = 4
    n_in = len(data)
    bit_buf = 0
    bit_mask = 0
    past_end = 0

    def get_bit() -> int:
        nonlocal pos, bit_buf, bit_mask, past_end
        bit_mask >>= 1
        if bit_mask == 0:
            if pos < n_in:
                bit_buf = data[pos]
                pos += 1
            else:
                bit_buf = 0
                past_end += 1
            bit_mask = 128
        return 1 if (bit_buf & bit_mask) else 0

    # Initialize adaptive symbol model
    sym_to_char = [0] * (N_CHAR + 1)
    char_to_sym = [0] * N_CHAR
    sym_freq = [0] * (N_CHAR + 1)
    sym_cum = [0] * (N_CHAR + 1)
    sym_cum[N_CHAR] = 0
    for sym in range(N_CHAR, 0, -1):
        ch = sym - 1
        char_to_sym[ch] = sym
        sym_to_char[sym] = ch
        sym_freq[sym] = 1
        sym_cum[sym - 1] = sym_cum[sym] + 1
    sym_freq[0] = 0

    # Static empirical cumulative frequency table for match positions
    position_cum = [0] * (N + 1)
    for i in range(N, 0, -1):
        position_cum[i - 1] = position_cum[i] + 10000 // (i + 200)

    # StartDecode: prime arithmetic decoder register
    low = 0
    high = Q4
    value = 0
    for _ in range(M + 2):
        value = (value << 1) + get_bit()

    text_buf = bytearray(b" " * (N - F) + b"\x00" * F)
    r = N - F
    out = bytearray()
    out_append = out.append

    while len(out) < textsize:
        if past_end > 8:
            break

        # DecodeChar
        rng = high - low
        c0 = sym_cum[0]
        x = ((value - low + 1) * c0 - 1) // rng
        lo, hi = 1, N_CHAR
        while lo < hi:
            mid = (lo + hi) >> 1
            if sym_cum[mid] > x:
                lo = mid + 1
            else:
                hi = mid
        sym = lo
        high = low + (rng * sym_cum[sym - 1]) // c0
        low = low + (rng * sym_cum[sym]) // c0
        while True:
            if low >= Q2:
                value -= Q2
                low -= Q2
                high -= Q2
            elif low >= Q1 and high <= Q3:
                value -= Q1
                low -= Q1
                high -= Q1
            elif high > Q2:
                break
            low <<= 1
            high <<= 1
            value = (value << 1) + get_bit()

        ch = sym_to_char[sym]

        # UpdateModel
        if sym_cum[0] >= MAX_CUM:
            c = 0
            for idx in range(N_CHAR, 0, -1):
                sym_cum[idx] = c
                f = (sym_freq[idx] + 1) >> 1
                sym_freq[idx] = f
                c += f
            sym_cum[0] = c

        i = sym
        sf = sym_freq[i]
        while sym_freq[i - 1] == sf:
            i -= 1
        if i < sym:
            ch_i = sym_to_char[i]
            ch_sym = sym_to_char[sym]
            sym_to_char[i] = ch_sym
            sym_to_char[sym] = ch_i
            char_to_sym[ch_i] = sym
            char_to_sym[ch_sym] = i
        sym_freq[i] += 1
        i -= 1
        while i >= 0:
            sym_cum[i] += 1
            i -= 1

        if ch < 256:
            out_append(ch)
            text_buf[r] = ch
            r = (r + 1) & N_MASK
        else:
            # DecodePosition
            rng = high - low
            pc0 = position_cum[0]
            x = ((value - low + 1) * pc0 - 1) // rng
            lo, hi = 1, N
            while lo < hi:
                mid = (lo + hi) >> 1
                if position_cum[mid] > x:
                    lo = mid + 1
                else:
                    hi = mid
            p_pos = lo - 1
            high = low + (rng * position_cum[p_pos]) // pc0
            low = low + (rng * position_cum[p_pos + 1]) // pc0
            while True:
                if low >= Q2:
                    value -= Q2
                    low -= Q2
                    high -= Q2
                elif low >= Q1 and high <= Q3:
                    value -= Q1
                    low -= Q1
                    high -= Q1
                elif high > Q2:
                    break
                low <<= 1
                high <<= 1
                value = (value << 1) + get_bit()

            src = (r - p_pos - 1) & N_MASK
            match_len = ch - 255 + THRESHOLD
            for k in range(match_len):
                b = text_buf[(src + k) & N_MASK]
                out_append(b)
                text_buf[r] = b
                r = (r + 1) & N_MASK

    return bytes(out[:textsize])


def cbs_rc4_crypt(data: bytes) -> bytes:
    """RC4 stream cipher using CodeBreaker's initial 256-byte permutation S-box."""
    s = bytearray(CBS_RC4_SBOX)
    out = bytearray(len(data))
    j = 0
    k = 0
    for idx, b in enumerate(data):
        j = (j + 1) & 0xFF
        k = (k + s[j]) & 0xFF
        s[j], s[k] = s[k], s[j]
        out[idx] = b ^ s[(s[j] + s[k]) & 0xFF]
    return bytes(out)


# ---------------------------------------------------------------------------
# PS2 Save Container Unpackers (.psv, .zip, .psu, .max, .cbs, .sps/.xps, dir)
# ---------------------------------------------------------------------------

def unpack_psv_bytes(raw: bytes, source: str = "<bytes>") -> SaveArchive:
    if len(raw) < 0xA0 or raw[:4] != b"\x00VSP":
        raise ValueError(f"Not a valid .psv file: {source}")
    save_type = struct.unpack_from("<I", raw, 0x3C)[0]
    if save_type != 2:
        raise ValueError(f"PSV saveType={save_type} is not a PS2 save (expected 2): {source}")

    num_files = struct.unpack_from("<I", raw, 0x64)[0]
    dir_name = _cstr(raw[0x80:0xA0])
    if 0xA0 + num_files * 60 > len(raw):
        raise ValueError(f"Truncated PSV file table ({num_files} entries): {source}")

    files: dict[str, bytes] = {}
    for i in range(num_files):
        off = 0xA0 + i * 60
        fsize = struct.unpack_from("<I", raw, off + 0x10)[0]
        fname = _cstr(raw[off + 0x18 : off + 0x38])
        fpos = struct.unpack_from("<I", raw, off + 0x38)[0]
        if fpos + fsize > len(raw):
            raise ValueError(f"PSV file '{fname}' out of bounds ({fpos}+{fsize} > {len(raw)})")
        files[fname] = raw[fpos : fpos + fsize]

    return SaveArchive("PSV", source, dir_name, files)


def unpack_psu_bytes(raw: bytes, source: str = "<bytes>") -> SaveArchive:
    if len(raw) < 512 * 3:
        raise ValueError(f"File too small to be a valid .psu archive: {source}")
    # Root directory entry (512 bytes)
    mode, _unused, dir_len = struct.unpack_from("<HHI", raw, 0)
    dir_name = _cstr(raw[0x40:0x60])
    if (mode & 0x0020) == 0 and dir_len < 2:
        raise ValueError(f"Invalid .psu root directory header (mode=0x{mode:04X}, len={dir_len}): {source}")
    num_files = max(0, dir_len - 2)

    # Skip root dir (512B), "." (512B), ".." (512B)
    pos = 512 * 3
    files: dict[str, bytes] = {}
    for i in range(num_files):
        if pos + 512 > len(raw):
            raise ValueError(f"Truncated .psu entry header #{i} at offset 0x{pos:X}: {source}")
        fmode, _funused, fsize = struct.unpack_from("<HHI", raw, pos)
        fname = _cstr(raw[pos + 0x40 : pos + 0x60])
        pos += 512
        if pos + fsize > len(raw):
            raise ValueError(f"Truncated .psu file '{fname}' ({fsize} bytes) at 0x{pos:X}: {source}")
        if (fmode & 0x0020) == 0 and fname not in (".", "..", ""):
            files[fname] = raw[pos : pos + fsize]
        pos += fsize
        pad = (1024 - (fsize % 1024)) % 1024
        pos += pad

    return SaveArchive("PSU", source, dir_name, files)


def pack_psu_bytes(dir_name: str, files: dict[str, bytes]) -> bytes:
    """Create a standard EMS/uLaunchELF .psu archive (useful for export & testing)."""
    out = bytearray()

    def make_entry(mode: int, length: int, name: str) -> bytes:
        ent = bytearray(512)
        struct.pack_into("<HHI", ent, 0, mode, 0, length)
        name_b = name.encode("ascii", errors="replace")[:31]
        ent[0x40 : 0x40 + len(name_b)] = name_b
        return bytes(ent)

    out.extend(make_entry(0x8427, len(files) + 2, dir_name))
    out.extend(make_entry(0x8427, 0, "."))
    out.extend(make_entry(0x8427, 0, ".."))
    for fname, fdata in files.items():
        out.extend(make_entry(0x8497, len(fdata), fname))
        out.extend(fdata)
        pad = (1024 - (len(fdata) % 1024)) % 1024
        if pad:
            out.extend(b"\x00" * pad)
    return bytes(out)


def unpack_max_bytes(raw: bytes, source: str = "<bytes>") -> SaveArchive:
    if len(raw) < 0x5C or raw[:12] != b"Ps2PowerSave":
        raise ValueError(f"Not a valid .max (Action Replay Max Drive) file: {source}")

    crc_stored = struct.unpack_from("<I", raw, 0x0C)[0]
    notes: list[str] = []
    if crc_stored != 0:
        tmp = bytearray(raw)
        tmp[0x0C:0x10] = b"\x00\x00\x00\x00"
        crc_calc = zlib.crc32(tmp) & 0xFFFFFFFF
        if crc_calc != crc_stored:
            raise ValueError(
                f"MAX CRC-32 mismatch (stored=0x{crc_stored:08X}, calc=0x{crc_calc:08X}): {source}"
            )
        notes.append(f"MAX CRC-32 OK (0x{crc_stored:08X})")

    dir_name = _cstr(raw[0x10:0x30])
    compressed_size, num_files, uncompressed_size = struct.unpack_from("<III", raw, 0x50)
    avail = len(raw) - 0x58
    if compressed_size != avail:
        notes.append(f"MAX header compressedSize={compressed_size} vs stream={avail}")

    unpacked = unlzari(raw[0x58:])
    if len(unpacked) < uncompressed_size:
        notes.append(f"LZARI produced {len(unpacked)}/{uncompressed_size} bytes")

    files: dict[str, bytes] = {}
    off = 0
    for i in range(num_files):
        if off + 36 > len(unpacked):
            raise ValueError(f"Truncated MAX entry header #{i} at 0x{off:X}: {source}")
        flen = struct.unpack_from("<I", unpacked, off)[0]
        fname = _cstr(unpacked[off + 4 : off + 36])
        off += 36
        if off + flen > len(unpacked):
            raise ValueError(
                f"Truncated MAX file '{fname}' ({flen} bytes at 0x{off:X} > {len(unpacked)}): {source}"
            )
        files[fname] = unpacked[off : off + flen]
        off += flen
        # AR Max 16-byte alignment relative to stream start (+8 mod 16)
        off += (16 - ((off + 8) % 16)) % 16

    return SaveArchive("MAX", source, dir_name, files, notes)


def unpack_cbs_bytes(raw: bytes, source: str = "<bytes>") -> SaveArchive:
    if len(raw) < 0x128 or raw[:4] != b"CFU\x00":
        raise ValueError(f"Not a valid .cbs (CodeBreaker) file: {source}")

    data_offset, decomp_size, _comp_size = struct.unpack_from("<III", raw, 0x08)
    if data_offset < 0x128 or data_offset >= len(raw):
        data_offset = 0x128
    dir_name = _cstr(raw[0x14:0x34])

    decrypted = cbs_rc4_crypt(raw[data_offset:])
    unpacked = zlib.decompress(decrypted)
    notes: list[str] = []
    if decomp_size and len(unpacked) != decomp_size:
        notes.append(f"CBS decompressedSize header={decomp_size} actual={len(unpacked)}")

    files: dict[str, bytes] = {}
    off = 0
    while off + 64 <= len(unpacked):
        flen = struct.unpack_from("<I", unpacked, off + 0x10)[0]
        fname = _cstr(unpacked[off + 0x20 : off + 0x40])
        off += 64
        if off + flen > len(unpacked):
            raise ValueError(
                f"Truncated CBS file '{fname}' ({flen} bytes > {len(unpacked) - off} left): {source}"
            )
        if fname:
            files[fname] = unpacked[off : off + flen]
        off += flen

    return SaveArchive("CBS", source, dir_name, files, notes)


def unpack_sps_bytes(raw: bytes, source: str = "<bytes>") -> SaveArchive:
    if len(raw) < 0x20 or raw[4:17] != b"SharkPortSave":
        raise ValueError(f"Not a valid .sps/.xps (SharkPort/X-Port) file: {source}")

    pos = 0x15
    for _ in range(3):  # game title, save date/name, comment
        if pos + 4 > len(raw):
            raise ValueError(f"Truncated SPS/XPS header strings: {source}")
        slen = struct.unpack_from("<I", raw, pos)[0]
        pos += 4 + slen
    if pos + 4 > len(raw):
        raise ValueError(f"Truncated SPS/XPS body size: {source}")
    body_len = struct.unpack_from("<I", raw, pos)[0]
    pos += 4
    body_start = pos
    body_end = body_start + body_len
    if body_end > len(raw):
        raise ValueError(f"SPS/XPS body out of bounds ({body_end} > {len(raw)}): {source}")

    notes: list[str] = []
    if len(raw) - body_end == 4:
        stored = struct.unpack_from("<I", raw, body_end)[0]
        if stored != 0:
            s = 0
            for b in raw[body_start:body_end]:
                s = (s + (b << (s % 24))) & 0xFFFFFFFF
            if s != stored:
                raise ValueError(
                    f"SPS/XPS checksum mismatch (stored=0x{stored:08X}, calc=0x{s:08X}): {source}"
                )
            notes.append(f"SPS/XPS checksum OK (0x{stored:08X})")

    # Main directory entry
    dir_entry_sz = struct.unpack_from("<H", raw, pos)[0]
    if dir_entry_sz < 0x46 or pos + dir_entry_sz > body_end:
        raise ValueError(f"Invalid SPS/XPS directory entry size {dir_entry_sz}: {source}")
    dir_name = _cstr(raw[pos + 2 : pos + 66])
    num_entries = struct.unpack_from("<I", raw, pos + 66)[0]
    num_files = max(0, num_entries - 2)
    pos += dir_entry_sz

    files: dict[str, bytes] = {}
    for i in range(num_files):
        if pos + 0x46 > body_end:
            raise ValueError(f"Truncated SPS/XPS file entry #{i} at 0x{pos:X}: {source}")
        esz = struct.unpack_from("<H", raw, pos)[0]
        fname = _cstr(raw[pos + 2 : pos + 66])
        flen = struct.unpack_from("<I", raw, pos + 66)[0]
        pos += esz
        if pos + flen > body_end:
            raise ValueError(f"Truncated SPS/XPS file '{fname}' ({flen} bytes): {source}")
        files[fname] = raw[pos : pos + flen]
        pos += flen

    fmt = "XPS" if source.lower().endswith(".xps") else "SPS"
    return SaveArchive(fmt, source, dir_name, files, notes)


def unpack_bytes(raw: bytes, source: str) -> SaveArchive:
    """Auto-detect PS2 container format from magic bytes (or extension fallback)."""
    if raw[:4] == b"\x00VSP":
        return unpack_psv_bytes(raw, source)
    if raw[:12] == b"Ps2PowerSave":
        return unpack_max_bytes(raw, source)
    if raw[:4] == b"CFU\x00":
        return unpack_cbs_bytes(raw, source)
    if len(raw) >= 17 and raw[4:17] == b"SharkPortSave":
        return unpack_sps_bytes(raw, source)
    if source.lower().endswith(".psu") or (len(raw) >= 1536 and (struct.unpack_from("<H", raw, 0)[0] & 0x8020) == 0x8020):
        return unpack_psu_bytes(raw, source)
    raise ValueError(f"Unrecognized PS2 save container format: {source}")


def unpack_zip_file(path: Path) -> SaveArchive:
    with zipfile.ZipFile(path, "r") as zf:
        members = [m for m in zf.infolist() if not m.is_dir()]
        # 1. Prefer nested PS2 save container (.psv/.psu/.max/.cbs/.sps/.xps)
        container_exts = (".psv", ".psu", ".max", ".cbs", ".sps", ".xps")
        for m in members:
            if m.filename.lower().endswith(container_exts):
                raw = zf.read(m)
                arc = unpack_bytes(raw, f"{path.name}!{m.filename}")
                arc.container_format = f"ZIP/{arc.container_format}"
                return arc

        # 2. Fallback: raw files directly inside ZIP
        files: dict[str, bytes] = {}
        dir_candidates: list[str] = []
        for m in members:
            parts = Path(m.filename).parts
            fname = parts[-1]
            files[fname] = zf.read(m)
            for p in parts[:-1]:
                if p.upper() in GAME_ID_MAP or p.upper().startswith(("BESLES-", "BASLUS-", "BISLPS-")):
                    dir_candidates.append(p)
        dir_name = _detect_dir_name(files, dir_candidates[0] if dir_candidates else path.stem)
        return SaveArchive("ZIP/RAW", str(path), dir_name, files)


def _detect_dir_name(files: dict[str, bytes], fallback: str) -> str:
    for fname in files:
        if fname.upper() in GAME_ID_MAP:
            return fname
    for fname, data in files.items():
        if len(data) == HEADER_SIZE and fname.upper().endswith("DOTHACK"):
            return fname
    return fallback


def unpack_directory(path: Path) -> SaveArchive:
    files = {p.name: p.read_bytes() for p in sorted(path.iterdir()) if p.is_file()}
    dir_name = _detect_dir_name(files, path.name)
    return SaveArchive("DIR", str(path), dir_name, files)


def load_save_archive(path: Path) -> SaveArchive:
    if path.is_dir():
        return unpack_directory(path)
    if not path.is_file():
        raise FileNotFoundError(f"Save path not found: {path}")
    if path.suffix.lower() == ".zip" or zipfile.is_zipfile(path):
        return unpack_zip_file(path)
    return unpack_bytes(path.read_bytes(), str(path))


# ---------------------------------------------------------------------------
# .hack//IMOQ Parsing, Inspection & PAL Conversion
# ---------------------------------------------------------------------------

def lookup_game(dir_name: str) -> GameMapping | None:
    return GAME_ID_MAP.get(dir_name.upper())


def compute_dhdata_checksum(data: bytes) -> int:
    return sum(data) & 0xFFFF


def format_playtime(frames: int, fps: int = 60) -> str:
    if frames < 0:
        return f"invalid ({frames})"
    total_sec = frames // fps
    hrs = total_sec // 3600
    mins = (total_sec % 3600) // 60
    secs = total_sec % 60
    return f"{hrs:02d}:{mins:02d}:{secs:02d}"


def decode_root_towns(mask: int) -> list[str]:
    return [sym for bit, sym, _label in ROOT_TOWN_BITS if mask & bit]


def build_default_cc_savedata_ex() -> bytes:
    """
    Build a clean 2,132-byte (0x0854) default ccSaveDataEx tail for NTSC-U Vol 1 -> PAL
    expansion when no --pal-template save directory is provided.

    Layout verified against clean PAL Vol 1..4 saves:
      - +0x0000..+0x02A0 (672B): 168 x empty item slot (FF FF FF 00, id=-1, qty=0)
      - +0x02A0..+0x0420 (384B): zeroed counters / flags
      - +0x0420..+0x0498 (120B): 0xFF (-1) uninitialized flag/index array
      - +0x0498..+0x0854 (956B): zeroed extra character blocks (chars 18-20) & counters
    """
    tail = bytearray(CC_SAVEDATA_EX_SIZE)
    empty_slot = b"\xFF\xFF\xFF\x00"
    for off in range(0x0000, 0x02A0, 4):
        tail[off : off + 4] = empty_slot
    for off in range(0x0420, 0x0498):
        tail[off] = 0xFF
    return bytes(tail)


def load_template_cc_savedata_ex(template_dir: Path) -> bytes:
    """Extract the exact 2,132-byte ccSaveDataEx tail from an occupied slot in a PAL template."""
    arc = unpack_directory(template_dir)
    hdr_name = _find_header_file(arc)
    if hdr_name and len(arc.files[hdr_name]) == HEADER_SIZE:
        hdr = arc.files[hdr_name]
        for slot in range(NUM_SLOTS):
            used = struct.unpack_from("<b", hdr, slot * SLOT_SIZE)[0]
            fname = f"dhdata{slot + 1:02d}"
            if used != 0 and fname in arc.files and len(arc.files[fname]) == DHDATA_PAL_SIZE:
                return arc.files[fname][DHDATA_NTSC_V1_SIZE:DHDATA_PAL_SIZE]
    # Fallback: scan dhdata01..12 for any 36,228-byte file with non-zero tail
    for slot in range(NUM_SLOTS):
        fname = f"dhdata{slot + 1:02d}"
        if fname in arc.files and len(arc.files[fname]) == DHDATA_PAL_SIZE:
            tail = arc.files[fname][DHDATA_NTSC_V1_SIZE:DHDATA_PAL_SIZE]
            if any(tail):
                return tail
    return build_default_cc_savedata_ex()


def _find_header_file(arc: SaveArchive) -> str | None:
    if arc.dir_name in arc.files and len(arc.files[arc.dir_name]) == HEADER_SIZE:
        return arc.dir_name
    for fname, data in arc.files.items():
        if len(data) == HEADER_SIZE and fname.upper() in GAME_ID_MAP:
            return fname
    for fname, data in arc.files.items():
        if len(data) == HEADER_SIZE and fname.upper().endswith("DOTHACK"):
            return fname
    return None


def inspect_archive(arc: SaveArchive) -> dict:
    game = lookup_game(arc.dir_name)
    hdr_name = _find_header_file(arc)
    hdr = arc.files[hdr_name] if hdr_name else b""

    slots_info: list[dict] = []
    for idx in range(NUM_SLOTS):
        slot_num = idx + 1
        fname = f"dhdata{slot_num:02d}"
        dh = arc.files.get(fname)
        if len(hdr) == HEADER_SIZE:
            used, level, data_flag, parody_mode, name_raw, csum_stored, playtime = struct.unpack_from(
                "<bbbb18sHi", hdr, idx * SLOT_SIZE
            )
            name = _cstr(name_raw)
        else:
            used = 1 if (dh and any(dh[:16])) else 0
            level = data_flag = parody_mode = csum_stored = playtime = 0
            name = _cstr(dh[OFF_PLAYER_NAME : OFF_PLAYER_NAME + 24]) if dh else ""

        if used == 0:
            continue

        entry: dict = {
            "slot": slot_num,
            "file": fname,
            "file_size": len(dh) if dh is not None else 0,
            "name": name,
            "level": level,
            "data_flag": data_flag,
            "data_flag_label": DATA_FLAG_LABELS.get(data_flag, f"Unknown({data_flag})"),
            "parody_mode": parody_mode,
            "playtime_frames": playtime,
            "playtime_60fps": format_playtime(playtime, 60),
            "playtime_50fps": format_playtime(playtime, 50),
            "checksum_stored": csum_stored,
            "checksum_calc": None,
            "checksum_ok": False,
            "gp": None,
            "hp": None,
            "sp": None,
            "root_towns_mask": None,
            "root_towns": [],
            "internal_data_flag": None,
        }

        if dh is not None and len(dh) >= DHDATA_NTSC_V1_SIZE:
            calc = compute_dhdata_checksum(dh)
            entry["checksum_calc"] = calc
            entry["checksum_ok"] = (calc == csum_stored)
            entry["gp"] = struct.unpack_from("<I", dh, OFF_GP)[0]
            entry["hp"], entry["sp"] = struct.unpack_from("<HH", dh, OFF_KITE_HP)
            rt_mask = dh[OFF_ROOT_TOWNS]
            entry["root_towns_mask"] = rt_mask
            entry["root_towns"] = decode_root_towns(rt_mask)
            entry["internal_data_flag"] = dh[OFF_DATA_FLAG]
            if not entry["name"]:
                entry["name"] = _cstr(dh[OFF_PLAYER_NAME : OFF_PLAYER_NAME + 24])

        slots_info.append(entry)

    dh_sizes = sorted({len(arc.files[f"dhdata{i:02d}"]) for i in range(1, NUM_SLOTS + 1) if f"dhdata{i:02d}" in arc.files})
    return {
        "source": arc.source,
        "format": arc.container_format,
        "dir_name": arc.dir_name,
        "game_title": game.title if game else "Unknown PS2 Save",
        "volume": game.volume if game else None,
        "region": game.region if game else "Unknown",
        "pal_dir": game.pal_dir if game else None,
        "file_count": len(arc.files),
        "files": {k: len(v) for k, v in sorted(arc.files.items())},
        "dhdata_sizes": dh_sizes,
        "occupied_slots": slots_info,
        "notes": arc.notes,
    }


def print_inspection(info: dict) -> None:
    print("=" * 78)
    print(f"Source   : {info['source']} [{info['format']}]")
    print(f"Save ID  : {info['dir_name']}  ->  {info['game_title']} ({info['region']})")
    if info["pal_dir"]:
        status = "native PAL" if info["dir_name"].upper() == info["pal_dir"] else f"converts -> {info['pal_dir']}"
        print(f"PAL ID   : {info['pal_dir']} ({status})")
    sz_desc = ", ".join(
        f"{s}B (0x{s:04X})" + (" [NTSC-U Vol.1]" if s == DHDATA_NTSC_V1_SIZE else " [PAL/Ex]" if s == DHDATA_PAL_SIZE else "")
        for s in info["dhdata_sizes"]
    )
    print(f"Files    : {info['file_count']} files | dhdata sizes: {sz_desc or 'none'}")
    for note in info["notes"]:
        print(f"Note     : {note}")

    slots = info["occupied_slots"]
    if not slots:
        print("Slots    : (no occupied save slots)")
        return

    print(f"Occupied : {len(slots)}/{NUM_SLOTS} slot(s)")
    print("-" * 78)
    for s in slots:
        csum_str = (
            f"0x{s['checksum_stored']:04X} OK"
            if s["checksum_ok"]
            else f"0x{s['checksum_stored']:04X} MISMATCH (calc=0x{s['checksum_calc']:04X})"
            if s["checksum_calc"] is not None
            else f"0x{s['checksum_stored']:04X} (missing file)"
        )
        rt_syms = "/".join(s["root_towns"]) if s["root_towns"] else "-"
        rt_str = f"0x{s['root_towns_mask']:02X} [{rt_syms}]" if s["root_towns_mask"] is not None else "N/A"
        gp_str = f"{s['gp']:,} GP" if s["gp"] is not None else "N/A"
        hp_sp = f"HP {s['hp']} / SP {s['sp']}" if s["hp"] is not None else "N/A"
        pt_fps = s["playtime_50fps"] if info["region"] == "PAL" else s["playtime_60fps"]
        pt_tag = "50Hz" if info["region"] == "PAL" else "60Hz"
        pm_str = f"{s['parody_mode']} ({'ON' if s['parody_mode'] else 'OFF'})"
        df_extra = ""
        if s["internal_data_flag"] is not None and s["internal_data_flag"] != s["data_flag"]:
            df_extra = f" [dhdata=0x{s['internal_data_flag']:02X}!]"
        print(
            f"  Slot {s['slot']:02d} ({s['file']}, {s['file_size']}B): "
            f"{s['name']!r:12s} | Lv.{s['level']:<3d} | {gp_str:>13s} | {hp_sp:<17s}"
        )
        print(
            f"          PlayTime={pt_fps} ({pt_tag}, {s['playtime_frames']}f) | "
            f"DataFlag={s['data_flag']} ({s['data_flag_label']}){df_extra} | Parody={pm_str}"
        )
        print(f"          RootTowns={rt_str:<20s} | Checksum={csum_str}")


def parse_data_flag_overrides(specs: list[str]) -> dict[int, int]:
    overrides: dict[int, int] = {}
    for raw in specs:
        for item in raw.split(","):
            item = item.strip()
            if not item:
                continue
            m = re.fullmatch(r"(\d+):(\d+)", item)
            if not m:
                raise ValueError(f"Invalid --set-data-flag '{item}'; expected <slot:val> (e.g. 2:1)")
            slot, val = int(m.group(1)), int(m.group(2))
            if not (1 <= slot <= NUM_SLOTS):
                raise ValueError(f"--set-data-flag slot {slot} out of range 1..{NUM_SLOTS}")
            if not (0 <= val <= 4):
                raise ValueError(f"--set-data-flag value {val} out of range 0..4")
            overrides[slot] = val
    return overrides


def convert_to_pal_mc0(
    input_path: Path,
    output_mc0: Path,
    pal_template: Path | None = None,
    data_flag_overrides: dict[int, int] | None = None,
) -> Path:
    arc = load_save_archive(input_path)
    game = lookup_game(arc.dir_name)
    if game is None:
        raise ValueError(
            f"Save directory '{arc.dir_name}' is not a recognized .hack//IMOQ save ID. "
            f"Expected one of: {', '.join(sorted(GAME_ID_MAP))}"
        )

    hdr_name = _find_header_file(arc)
    if hdr_name is None:
        raise ValueError(f"336-byte .hack//IMOQ header file not found inside {input_path}")
    hdr = bytearray(arc.files[hdr_name])
    if len(hdr) != HEADER_SIZE:
        raise ValueError(f"Header '{hdr_name}' has unexpected size {len(hdr)} (expected {HEADER_SIZE})")

    # Resolve ccSaveDataEx tail (only needed if expanding 34,096B -> 36,228B)
    if pal_template is not None:
        if not pal_template.is_dir():
            raise FileNotFoundError(f"PAL template directory not found: {pal_template}")
        cc_ex_tail = load_template_cc_savedata_ex(pal_template)
        tail_src = f"template ({pal_template.name})"
    else:
        cc_ex_tail = build_default_cc_savedata_ex()
        tail_src = "built-in clean default"

    overrides = data_flag_overrides or {}
    pal_dir = output_mc0 / game.pal_dir
    pal_dir.mkdir(parents=True, exist_ok=True)

    # Remove stale NTSC icon files if converting into an existing folder
    for stale in ("icon10.ico", "icon11.ico", "icon12.ico"):
        sp = pal_dir / stale
        if sp.exists():
            sp.unlink()

    out_files: dict[str, bytes] = {}
    expanded_count = 0
    padded_missing = 0

    for idx in range(NUM_SLOTS):
        slot_num = idx + 1
        fname = f"dhdata{slot_num:02d}"
        slot_off = idx * SLOT_SIZE
        used = struct.unpack_from("<b", hdr, slot_off)[0]

        raw_dh = arc.files.get(fname)
        if raw_dh is None:
            dh = bytearray(DHDATA_PAL_SIZE)
            padded_missing += 1
        elif len(raw_dh) == DHDATA_NTSC_V1_SIZE:
            dh = bytearray(raw_dh)
            if used != 0:
                dh.extend(cc_ex_tail)
            else:
                dh.extend(b"\x00" * CC_SAVEDATA_EX_SIZE)
            expanded_count += 1
        elif len(raw_dh) == DHDATA_PAL_SIZE:
            dh = bytearray(raw_dh)
        else:
            raise ValueError(
                f"Unexpected {fname} size {len(raw_dh)} bytes (expected {DHDATA_NTSC_V1_SIZE} or {DHDATA_PAL_SIZE})"
            )

        if slot_num in overrides:
            new_df = overrides[slot_num]
            struct.pack_into("<b", hdr, slot_off + 2, new_df)
            dh[OFF_DATA_FLAG] = new_df
            if used == 0:
                print(f"[warn] Applied --set-data-flag {slot_num}:{new_df} to an unoccupied slot")

        if used != 0:
            csum = compute_dhdata_checksum(dh)
            struct.pack_into("<H", hdr, slot_off + 22, csum)

        out_files[fname] = bytes(dh)

    out_files[game.pal_dir] = bytes(hdr)

    # Populate valid PAL icon.sys + iconX0..X2.icn
    vol = game.volume
    expected_icons = ["icon.sys", f"icon{vol}0.icn", f"icon{vol}1.icn", f"icon{vol}2.icn"]
    if pal_template is not None:
        for ic in expected_icons:
            tp = pal_template / ic
            if tp.is_file():
                out_files[ic] = tp.read_bytes()
    # Fill any icon files not supplied by template from the unpacked archive
    if "icon.sys" not in out_files and "icon.sys" in arc.files:
        icon_sys = arc.files["icon.sys"]
        # NTSC-U Part 1 uses icon10.ico..icon12.ico while PAL Part 1 uses icon10.icn..icon12.icn
        if vol == 1 and any(f"icon1{n}.ico" in arc.files for n in range(3)):
            icon_sys = icon_sys.replace(b"icon10.ico", b"icon10.icn")
            icon_sys = icon_sys.replace(b"icon11.ico", b"icon11.icn")
            icon_sys = icon_sys.replace(b"icon12.ico", b"icon12.icn")
        out_files["icon.sys"] = icon_sys
    for n in range(3):
        icn_name = f"icon{vol}{n}.icn"
        ico_name = f"icon{vol}{n}.ico"
        if icn_name not in out_files:
            if icn_name in arc.files:
                out_files[icn_name] = arc.files[icn_name]
            elif ico_name in arc.files:
                out_files[icn_name] = arc.files[ico_name]

    # Write all output files deterministically
    for fname, fdata in sorted(out_files.items()):
        (pal_dir / fname).write_bytes(fdata)

    # Post-write integrity verification
    verify_arc = unpack_directory(pal_dir)
    verify_info = inspect_archive(verify_arc)
    for slot in verify_info["occupied_slots"]:
        if slot["file_size"] != DHDATA_PAL_SIZE:
            raise RuntimeError(f"Verification failed: {slot['file']} size={slot['file_size']} != {DHDATA_PAL_SIZE}")
        if not slot["checksum_ok"]:
            raise RuntimeError(
                f"Verification failed: {slot['file']} checksum mismatch "
                f"(stored=0x{slot['checksum_stored']:04X}, calc=0x{slot['checksum_calc']:04X})"
            )

    print(
        f"[convert] {input_path.name} ({arc.container_format}, {arc.dir_name}) -> {pal_dir}\n"
        f"          {game.title} | expanded={expanded_count} (tail={tail_src}) | "
        f"padded_missing={padded_missing} | files={len(out_files)} | "
        f"occupied={len(verify_info['occupied_slots'])} (all checksums OK)"
    )
    return pal_dir


def resolve_inspect_targets(path: Path) -> list[Path]:
    """If path is a parent mc0 folder containing *DOTHACK save dirs, inspect all of them."""
    if path.is_dir():
        direct_files = [p for p in path.iterdir() if p.is_file()]
        if any(p.name.startswith("dhdata") or p.name.upper() in GAME_ID_MAP for p in direct_files):
            return [path]
        subdirs = [
            d for d in sorted(path.iterdir())
            if d.is_dir() and (d.name.upper() in GAME_ID_MAP or any(d.glob("dhdata*")))
        ]
        if subdirs:
            return subdirs
    return [path]


def main(argv: list[str] | None = None) -> int:
    if hasattr(sys.stdout, "reconfigure"):
        try:
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass

    parser = argparse.ArgumentParser(
        description="PS2 Save Importer, Inspector & .hack//IMOQ PAL Converter (pure Python stdlib)"
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument(
        "--inspect",
        type=Path,
        metavar="PATH",
        help="Inspect a PS2 save container (.psv/.zip/.psu/.max/.cbs/.sps/.xps) or mc0 save directory",
    )
    mode.add_argument(
        "--convert",
        type=Path,
        metavar="INPUT",
        help="Unpack & convert a PS2 save container (or save dir) to PAL BESLES-52xxxDOTHACK format",
    )
    parser.add_argument(
        "--output-mc0",
        type=Path,
        metavar="DIR",
        help="Output mc0 directory (required with --convert; creates <DIR>/BESLES-52xxxDOTHACK/)",
    )
    parser.add_argument(
        "--pal-template",
        type=Path,
        metavar="DIR",
        help="Optional clean PAL save dir (e.g. BESLES-52237DOTHACK) for exact PAL icons & ccSaveDataEx tail",
    )
    parser.add_argument(
        "--set-data-flag",
        action="append",
        default=[],
        metavar="SLOT:VAL",
        help="Override clear Data Flag (0..4) for slot 1..12 (e.g. --set-data-flag 2:1); repeatable",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Output inspection report as JSON (with --inspect)",
    )
    args = parser.parse_args(argv)

    if args.inspect is not None:
        targets = resolve_inspect_targets(args.inspect)
        reports = [inspect_archive(load_save_archive(t)) for t in targets]
        if args.json:
            print(json.dumps(reports if len(reports) > 1 else reports[0], indent=2, ensure_ascii=False))
        else:
            for r in reports:
                print_inspection(r)
        return 0

    if args.output_mc0 is None:
        parser.error("--output-mc0 is required when using --convert")

    overrides = parse_data_flag_overrides(args.set_data_flag)
    pal_dir = convert_to_pal_mc0(
        args.convert,
        args.output_mc0,
        pal_template=args.pal_template,
        data_flag_overrides=overrides,
    )
    print_inspection(inspect_archive(unpack_directory(pal_dir)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
