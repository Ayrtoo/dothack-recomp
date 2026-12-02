#!/usr/bin/env python3
"""
Cross-Game HD UI / Font / Portrait / World Texture Pack Catalog & Validator
for .hack//IMOQ (INFECTION / MUTATION / OUTBREAK / QUARANTINE).

Zero third-party dependencies (pure Python 3 stdlib).

Modes:
  1. Catalog & Deduplicate (--input / --dirs + --output):
     - Scans one or more --dump-textures folders containing <16hex>_<W>x<H>.png files
     - Identifies textures shared across multiple IMOQ titles vs game-specific textures
     - Classifies textures into ui_fonts / icons / portraits / world buckets using
       resolution, aspect ratio, and pure-Python PNG alpha-plane analysis
     - Writes deduplicated PNGs into:
         shared_imoq/{ui_fonts,icons,portraits,world}/
         <game>_only/{ui_fonts,icons,portraits,world}/
     - Emits manifest.json mapping 16-hex hash -> games, dimensions, alpha, category, path

  2. Verify HD Pack (--verify-pack <pack_dir>):
     - Validates every PNG recursively under <pack_dir>
     - Enforces valid 16-hex hash filename prefix (<16hex>.png or <16hex>_<tag>.png)
     - Verifies PNG structure, chunk CRC-32, IHDR dimensions, color/alpha format, zlib IDAT
     - Detects duplicate 16-hex hash collisions across subfolders
     - Reports upscale factors if a catalog manifest.json is present or passed via --manifest
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import zlib
from dataclasses import dataclass
from pathlib import Path

DUMP_PNG_RE = re.compile(r"^([0-9a-fA-F]{16})_(\d+)x(\d+)\.png$")
PACK_PNG_RE = re.compile(r"^([0-9a-fA-F]{16})(?:_(.+))?\.png$")
PNG_SIG = b"\x89PNG\r\n\x1a\n"

VALID_CATEGORIES = ("ui_fonts", "icons", "portraits", "world")

COLOR_TYPE_NAMES = {
    0: "grayscale",
    2: "rgb",
    3: "indexed",
    4: "grayscale+alpha",
    6: "rgba",
}


@dataclass
class PngInfo:
    width: int
    height: int
    bit_depth: int
    color_type: int
    interlace: int
    has_alpha_channel: bool
    alpha_mode: str            # "opaque" | "cutout" | "gradual" | "indexed-trns" | "unknown"
    transparent_ratio: float
    file_size: int
    sha256: str


# ---------------------------------------------------------------------------
# Pure-Python PNG Parser, CRC Verifier & Alpha-Plane Classifier
# ---------------------------------------------------------------------------

def inspect_png(path: Path, max_alpha_rows: int = 256, verify_idat_full: bool = True) -> PngInfo:
    raw = path.read_bytes()
    if len(raw) < 33 or raw[:8] != PNG_SIG:
        raise ValueError("Invalid PNG signature")

    pos = 8
    w = h = bd = ct = ilace = 0
    found_ihdr = False
    found_iend = False
    has_trns = False
    idat = bytearray()

    while pos + 8 <= len(raw):
        clen, ctype = struct.unpack(">I4s", raw[pos : pos + 8])
        end = pos + 8 + clen
        if end + 4 > len(raw):
            raise ValueError(f"Truncated PNG chunk {ctype!r} at offset {pos}")
        cdata = raw[pos + 8 : end]
        crc_stored = struct.unpack(">I", raw[end : end + 4])[0]
        crc_calc = zlib.crc32(raw[pos + 4 : end]) & 0xFFFFFFFF
        if crc_stored != crc_calc:
            raise ValueError(
                f"CRC mismatch in chunk {ctype!r} (stored=0x{crc_stored:08X}, calc=0x{crc_calc:08X})"
            )
        if ctype == b"IHDR":
            if clen != 13:
                raise ValueError(f"Invalid IHDR length {clen}")
            w, h, bd, ct, comp, flt, ilace = struct.unpack(">IIBBBBB", cdata)
            if comp != 0 or flt != 0 or ilace not in (0, 1):
                raise ValueError(f"Unsupported PNG header flags comp={comp} flt={flt} ilace={ilace}")
            if ct not in COLOR_TYPE_NAMES:
                raise ValueError(f"Invalid PNG color type {ct}")
            if w <= 0 or h <= 0:
                raise ValueError(f"Invalid PNG dimensions {w}x{h}")
            found_ihdr = True
        elif ctype == b"tRNS":
            has_trns = True
        elif ctype == b"IDAT":
            idat.extend(cdata)
        elif ctype == b"IEND":
            found_iend = True
            break
        pos = end + 4

    if not found_ihdr:
        raise ValueError("Missing IHDR chunk")
    if not found_iend:
        raise ValueError("Missing IEND chunk")
    if not idat:
        raise ValueError("Missing IDAT image data")

    has_alpha_channel = ct in (4, 6) or has_trns
    alpha_mode = "opaque" if not has_alpha_channel else "unknown"
    transparent_ratio = 0.0

    if verify_idat_full or has_alpha_channel:
        try:
            dec = zlib.decompress(bytes(idat))
        except zlib.error as exc:
            raise ValueError(f"Corrupt zlib IDAT stream: {exc}") from exc

        if ct == 6 and bd == 8 and ilace == 0:
            stride = 1 + w * 4
            expected = stride * h
            if len(dec) < expected:
                raise ValueError(f"Short IDAT payload ({len(dec)} < {expected} bytes for {w}x{h} RGBA)")
            rows = h if max_alpha_rows <= 0 else min(h, max_alpha_rows)
            alpha_mode, transparent_ratio = _classify_rgba8_alpha(dec, w, rows, stride)
        elif ct == 4 and bd == 8 and ilace == 0:
            stride = 1 + w * 2
            if len(dec) < stride * h:
                raise ValueError(f"Short IDAT payload ({len(dec)} < {stride * h} bytes for {w}x{h} GA)")
            rows = h if max_alpha_rows <= 0 else min(h, max_alpha_rows)
            alpha_mode, transparent_ratio = _classify_ga8_alpha(dec, w, rows, stride)
        elif ct == 3 and has_trns:
            alpha_mode = "indexed-trns"
        elif ct == 2 and bd == 8 and ilace == 0:
            stride = 1 + w * 3
            if len(dec) < stride * h:
                raise ValueError(f"Short IDAT payload ({len(dec)} < {stride * h} bytes for {w}x{h} RGB)")
            alpha_mode = "opaque" if not has_trns else "cutout"

    sha256 = hashlib.sha256(raw).hexdigest()
    return PngInfo(
        width=w,
        height=h,
        bit_depth=bd,
        color_type=ct,
        interlace=ilace,
        has_alpha_channel=has_alpha_channel,
        alpha_mode=alpha_mode,
        transparent_ratio=round(transparent_ratio, 4),
        file_size=len(raw),
        sha256=sha256,
    )


def _unfilter_plane_row(ft: int, raw_plane: bytes, prev: bytearray, w: int) -> bytearray:
    if ft == 0:
        return bytearray(raw_plane)
    if ft == 1:
        cur = bytearray(w)
        acc = 0
        for x, v in enumerate(raw_plane):
            acc = (acc + v) & 0xFF
            cur[x] = acc
        return cur
    if ft == 2:
        return bytearray((v + p) & 0xFF for v, p in zip(raw_plane, prev))
    if ft == 3:
        cur = bytearray(w)
        left = 0
        for x, v in enumerate(raw_plane):
            left = (v + ((left + prev[x]) >> 1)) & 0xFF
            cur[x] = left
        return cur
    if ft == 4:
        cur = bytearray(w)
        a = 0
        c = 0
        for x, v in enumerate(raw_plane):
            b = prev[x]
            p = a + b - c
            pa = p - a if p >= a else a - p
            pb = p - b if p >= b else b - p
            pc = p - c if p >= c else c - p
            pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
            val = (v + pr) & 0xFF
            cur[x] = val
            a = val
            c = b
        return cur
    raise ValueError(f"Invalid PNG scanline filter type {ft}")


def _classify_rgba8_alpha(dec: bytes, w: int, rows: int, stride: int) -> tuple[str, float]:
    """Unfilter only the alpha channel (byte 3 of every RGBA pixel) and classify alpha usage."""
    prev = bytearray(w)
    n_zero = 0
    n_semi = 0
    n_total = 0
    for y in range(rows):
        base = y * stride
        ft = dec[base]
        ra = dec[base + 4 : base + stride : 4]
        cur = _unfilter_plane_row(ft, ra, prev, w)
        prev = cur
        n_total += w
        c_ff = cur.count(255)
        if c_ff < w:
            c_00 = cur.count(0)
            n_zero += c_00
            n_semi += w - c_ff - c_00
    if n_total == 0:
        return "opaque", 0.0
    ratio = (n_zero + n_semi) / n_total
    if n_semi > 0:
        return "gradual", ratio
    if n_zero > 0:
        return "cutout", ratio
    return "opaque", 0.0


def _classify_ga8_alpha(dec: bytes, w: int, rows: int, stride: int) -> tuple[str, float]:
    prev = bytearray(w)
    n_zero = 0
    n_semi = 0
    n_total = 0
    for y in range(rows):
        base = y * stride
        ft = dec[base]
        ra = dec[base + 2 : base + stride : 2]
        cur = _unfilter_plane_row(ft, ra, prev, w)
        prev = cur
        n_total += w
        c_ff = cur.count(255)
        if c_ff < w:
            c_00 = cur.count(0)
            n_zero += c_00
            n_semi += w - c_ff - c_00
    if n_total == 0:
        return "opaque", 0.0
    ratio = (n_zero + n_semi) / n_total
    if n_semi > 0:
        return "gradual", ratio
    if n_zero > 0:
        return "cutout", ratio
    return "opaque", 0.0


# ---------------------------------------------------------------------------
# Heuristic Texture Bucket Classifier (ui_fonts / icons / portraits / world)
# ---------------------------------------------------------------------------

def classify_texture(w: int, h: int, alpha_mode: str) -> str:
    """
    Classify a dumped PS2 .hack//IMOQ texture into one of:
      - icons:     small UI/item/status icons (<=64px, or compact <=128x64 alpha strips)
      - ui_fonts:  wide UI/HUD/font sheets (e.g. 512x256, 512x128, 256x128, 128x32)
                   or anti-aliased (gradual-alpha) font/UI pages <= 512px
      - portraits: medium character portraits / bust sprites (128x128, 128x256, 256x256, 256x512)
                   with transparency or vertical portrait aspect ratio
      - world:     large atlases (1024x1024, 512x512) and opaque 3D environment/model textures
    """
    has_trans = alpha_mode in ("gradual", "cutout", "indexed-trns")
    max_dim = max(w, h)
    min_dim = min(w, h)

    # 1. Small icons (16x16, 32x32, 64x64, 64x32, etc.)
    if max_dim <= 64:
        return "icons"
    if max_dim <= 128 and min_dim <= 32 and has_trans:
        return "icons"

    # 2. Wide horizontal UI / HUD / Font sheets (2:1 or wider, width >= 128, height <= 256)
    if w >= 128 and h <= 256 and w >= h * 2:
        return "ui_fonts"

    # 3. Anti-aliased gradual-alpha UI/font sheets (<= 512px)
    if max_dim <= 512 and alpha_mode == "gradual":
        return "ui_fonts"

    # 4. Vertical portrait aspect ratios (64x128, 128x256, 256x512) or medium square alpha sprites
    if h >= w * 2 and max_dim <= 512:
        return "portraits"
    if (w, h) in ((128, 128), (256, 256)) and has_trans:
        return "portraits"

    # 5. Large texture atlases (1024x1024, 512x512) & opaque 3D world/model textures
    return "world"


# ---------------------------------------------------------------------------
# Input Parsing & Catalog Builder
# ---------------------------------------------------------------------------

def sanitize_label(label: str) -> str:
    clean = re.sub(r"[^a-zA-Z0-9_-]+", "_", label.strip().lower()).strip("_")
    return clean or "game"


def parse_input_specs(input_args: list[str], dir_args: list[str]) -> list[tuple[str, Path]]:
    entries: list[tuple[str, Path]] = []
    used_labels: set[str] = set()

    for spec in input_args:
        if "=" not in spec:
            raise ValueError(f"Invalid --input '{spec}': expected <game>=<dir> (e.g. infection=C:\\dump)")
        label, raw_dir = spec.split("=", 1)
        label = sanitize_label(label)
        p = Path(raw_dir).resolve()
        if not p.is_dir():
            raise FileNotFoundError(f"Input directory not found for '{label}': {p}")
        if label in used_labels:
            raise ValueError(f"Duplicate input label '{label}'")
        used_labels.add(label)
        entries.append((label, p))

    for idx, raw_dir in enumerate(dir_args, start=1):
        p = Path(raw_dir).resolve()
        if not p.is_dir():
            raise FileNotFoundError(f"Input directory not found: {p}")
        base = sanitize_label(p.name)
        label = base
        if label in used_labels:
            label = f"{base}_{idx}"
        used_labels.add(label)
        entries.append((label, p))

    return entries


def build_catalog(
    inputs: list[tuple[str, Path]],
    output_dir: Path,
    copy_mode: str = "copy",
    max_alpha_rows: int = 256,
) -> dict:
    # Map hash16 -> list of (game_label, file_path, fname_w, fname_h)
    occurrences: dict[str, list[tuple[str, Path, int, int]]] = collections.defaultdict(list)
    skipped_files: list[str] = []
    per_game_total: dict[str, int] = {label: 0 for label, _ in inputs}

    for label, dpath in inputs:
        seen_in_game: set[str] = set()
        for p in sorted(dpath.rglob("*.png")):
            m = DUMP_PNG_RE.match(p.name)
            if not m:
                skipped_files.append(f"{label}:{p.name}")
                continue
            h16 = m.group(1).lower()
            fw, fh = int(m.group(2)), int(m.group(3))
            if h16 in seen_in_game:
                continue
            seen_in_game.add(h16)
            occurrences[h16].append((label, p, fw, fh))
            per_game_total[label] += 1

    output_dir.mkdir(parents=True, exist_ok=True)

    textures_manifest: dict[str, dict] = {}
    category_counts: dict[str, int] = collections.Counter()
    bucket_counts: dict[str, int] = collections.Counter()
    shared_count = 0
    unique_counts: dict[str, int] = collections.Counter()
    dim_mismatches: list[str] = []
    variant_warnings: list[str] = []

    for h16 in sorted(occurrences.keys()):
        occ = occurrences[h16]
        games = [g for g, _, _, _ in occ]
        primary_game, primary_path, fw, fh = occ[0]
        info = inspect_png(primary_path, max_alpha_rows=max_alpha_rows, verify_idat_full=True)

        if (info.width, info.height) != (fw, fh):
            dim_mismatches.append(
                f"{primary_game}:{primary_path.name} (filename={fw}x{fh}, ihdr={info.width}x{info.height})"
            )

        # Check if secondary games have identical bytes for the same content hash
        variants: list[dict] = []
        for g, p, ow, oh in occ[1:]:
            sha_other = hashlib.sha256(p.read_bytes()).hexdigest()
            if sha_other != info.sha256 or (ow, oh) != (fw, fh):
                variants.append({"game": g, "file": p.name, "sha256": sha_other})
                variant_warnings.append(f"{h16}: {g} differs from {primary_game}")

        category = classify_texture(info.width, info.height, info.alpha_mode)
        is_shared = len(games) >= 2
        if is_shared:
            shared_count += 1
            rel_dir = Path("shared_imoq") / category
            bucket_counts[f"shared_imoq/{category}"] += 1
        else:
            unique_counts[primary_game] += 1
            rel_dir = Path(f"{primary_game}_only") / category
            bucket_counts[f"{primary_game}_only/{category}"] += 1
        category_counts[category] += 1

        out_name = f"{h16}_{info.width}x{info.height}.png"
        rel_path = (rel_dir / out_name).as_posix()
        dst_path = output_dir / rel_dir / out_name

        if copy_mode != "manifest-only":
            dst_path.parent.mkdir(parents=True, exist_ok=True)
            if copy_mode == "hardlink":
                if dst_path.exists():
                    dst_path.unlink()
                try:
                    os.link(primary_path, dst_path)
                except OSError:
                    shutil.copy2(primary_path, dst_path)
            else:
                shutil.copy2(primary_path, dst_path)

        entry = {
            "games": games,
            "shared": is_shared,
            "width": info.width,
            "height": info.height,
            "bit_depth": info.bit_depth,
            "color_type": COLOR_TYPE_NAMES.get(info.color_type, str(info.color_type)),
            "has_alpha_channel": info.has_alpha_channel,
            "alpha_mode": info.alpha_mode,
            "transparent_ratio": info.transparent_ratio,
            "category": category,
            "relative_path": rel_path,
            "file_size": info.file_size,
            "sha256": info.sha256,
        }
        if variants:
            entry["variants"] = variants
        textures_manifest[h16] = entry

    manifest = {
        "schema_version": 1,
        "summary": {
            "inputs": {label: str(p) for label, p in inputs},
            "per_game_texture_counts": per_game_total,
            "total_unique_hashes": len(textures_manifest),
            "shared_imoq_count": shared_count,
            "game_specific_counts": dict(sorted(unique_counts.items())),
            "category_counts": {k: category_counts.get(k, 0) for k in VALID_CATEGORIES},
            "bucket_counts": dict(sorted(bucket_counts.items())),
            "skipped_non_dump_pngs": len(skipped_files),
            "dimension_mismatches": dim_mismatches,
            "variant_warnings": variant_warnings,
        },
        "textures": textures_manifest,
    }

    manifest_path = output_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def print_catalog_summary(manifest: dict, output_dir: Path) -> None:
    s = manifest["summary"]
    print("=" * 74)
    print(f"HD Texture Catalog built -> {output_dir}")
    print("=" * 74)
    for g, cnt in s["per_game_texture_counts"].items():
        print(f"  Input [{g:12s}] : {cnt:5d} textures ({s['inputs'][g]})")
    print("-" * 74)
    print(f"  Total unique hashes : {s['total_unique_hashes']}")
    print(f"  Shared across IMOQ  : {s['shared_imoq_count']}")
    for g, cnt in s["game_specific_counts"].items():
        print(f"  {g}_only        : {cnt}")
    print("  By category         : " + ", ".join(f"{k}={v}" for k, v in s["category_counts"].items()))
    print("  Buckets:")
    for b, cnt in s["bucket_counts"].items():
        print(f"    {b:32s} : {cnt}")
    if s["skipped_non_dump_pngs"]:
        print(f"  [note] Skipped {s['skipped_non_dump_pngs']} PNG(s) not matching <16hex>_<W>x<H>.png")
    if s["dimension_mismatches"]:
        print(f"  [warn] Dimension mismatches: {len(s['dimension_mismatches'])}")
    if s["variant_warnings"]:
        print(f"  [warn] Hash variants across games: {len(s['variant_warnings'])}")
    print(f"  Manifest written    : {output_dir / 'manifest.json'}")


# ---------------------------------------------------------------------------
# HD Texture Pack Validator (--verify-pack)
# ---------------------------------------------------------------------------

def verify_pack(pack_dir: Path, manifest_path: Path | None = None, max_alpha_rows: int = 256) -> dict:
    if not pack_dir.is_dir():
        raise FileNotFoundError(f"Texture pack directory not found: {pack_dir}")

    ref_manifest: dict | None = None
    mpath = manifest_path or (pack_dir / "manifest.json")
    if mpath.is_file():
        ref_manifest = json.loads(mpath.read_text(encoding="utf-8"))

    errors: list[str] = []
    warnings: list[str] = []
    seen_hashes: dict[str, list[str]] = collections.defaultdict(list)
    valid_count = 0
    upscaled_count = 0
    alpha_counts: dict[str, int] = collections.Counter()

    png_files = sorted(pack_dir.rglob("*.png"))
    for p in png_files:
        rel = p.relative_to(pack_dir).as_posix()
        m = PACK_PNG_RE.match(p.name)
        if not m:
            errors.append(f"Invalid hash prefix (expected <16hex>.png or <16hex>_*.png): {rel}")
            continue
        h16 = m.group(1).lower()
        seen_hashes[h16].append(rel)

        try:
            info = inspect_png(p, max_alpha_rows=max_alpha_rows, verify_idat_full=True)
        except ValueError as exc:
            errors.append(f"Corrupt/invalid PNG {rel}: {exc}")
            continue

        if info.bit_depth not in (8, 16):
            warnings.append(f"Unusual bit depth {info.bit_depth} in {rel} (8-bit RGBA recommended)")
        if not info.has_alpha_channel:
            warnings.append(f"No alpha channel ({COLOR_TYPE_NAMES.get(info.color_type, info.color_type)}) in {rel}")
        if info.width > 8192 or info.height > 8192:
            warnings.append(f"Very large texture {info.width}x{info.height} in {rel} (may exceed GPU limits)")

        # If filename encodes original <W>x<H>, check aspect ratio consistency
        dm = DUMP_PNG_RE.match(p.name)
        if dm:
            fw, fh = int(dm.group(2)), int(dm.group(3))
            if fw > 0 and fh > 0:
                if info.width * fh != info.height * fw:
                    warnings.append(
                        f"Aspect ratio differs from filename tag in {rel}: "
                        f"actual={info.width}x{info.height} vs tag={fw}x{fh}"
                    )
                elif info.width > fw or info.height > fh:
                    upscaled_count += 1
        elif ref_manifest and h16 in ref_manifest.get("textures", {}):
            orig = ref_manifest["textures"][h16]
            ow, oh = orig["width"], orig["height"]
            if info.width > ow or info.height > oh:
                upscaled_count += 1
            if info.width * oh != info.height * ow:
                warnings.append(
                    f"Aspect ratio differs from manifest in {rel}: "
                    f"actual={info.width}x{info.height} vs orig={ow}x{oh}"
                )

        alpha_counts[info.alpha_mode] += 1
        valid_count += 1

    # Detect duplicate 16-hex hash collisions across subfolders
    duplicates: dict[str, list[str]] = {h: paths for h, paths in sorted(seen_hashes.items()) if len(paths) > 1}
    for h16, paths in duplicates.items():
        errors.append(f"Duplicate hash collision {h16}: {', '.join(paths)}")

    ok = len(errors) == 0 and len(png_files) > 0
    if len(png_files) == 0:
        errors.append(f"No PNG files found under {pack_dir}")

    return {
        "pack_dir": str(pack_dir),
        "ok": ok,
        "total_pngs": len(png_files),
        "valid_pngs": valid_count,
        "unique_hashes": len(seen_hashes),
        "duplicate_hashes": duplicates,
        "upscaled_pngs": upscaled_count,
        "alpha_modes": dict(sorted(alpha_counts.items())),
        "errors": errors,
        "warnings": warnings,
    }


def print_verify_report(rep: dict) -> None:
    status = "PASS" if rep["ok"] else "FAIL"
    print("=" * 74)
    print(f"HD Texture Pack Verification [{status}]: {rep['pack_dir']}")
    print("=" * 74)
    print(f"  PNG files scanned   : {rep['total_pngs']}")
    print(f"  Valid PNGs          : {rep['valid_pngs']}")
    print(f"  Unique 16-hex hashes: {rep['unique_hashes']}")
    print(f"  Duplicate collisions: {len(rep['duplicate_hashes'])}")
    print(f"  Upscaled HD textures: {rep['upscaled_pngs']}")
    print(f"  Alpha breakdown     : {rep['alpha_modes']}")
    if rep["warnings"]:
        print(f"  Warnings ({len(rep['warnings'])}):")
        for w in rep["warnings"][:20]:
            print(f"    [WARN] {w}")
        if len(rep["warnings"]) > 20:
            print(f"    ... and {len(rep['warnings']) - 20} more warning(s)")
    if rep["errors"]:
        print(f"  Errors ({len(rep['errors'])}):")
        for e in rep["errors"][:30]:
            print(f"    [ERR ] {e}")
        if len(rep["errors"]) > 30:
            print(f"    ... and {len(rep['errors']) - 30} more error(s)")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Cross-game HD UI/Font/Portrait/World Texture Pack Catalog & Validator for .hack//IMOQ"
    )
    parser.add_argument(
        "--input",
        nargs="+",
        action="extend",
        default=[],
        metavar="GAME=DIR",
        help="Named --dump-textures input(s), e.g. --input infection=<dir> mutation=<dir>",
    )
    parser.add_argument(
        "--dirs",
        nargs="+",
        action="extend",
        default=[],
        metavar="DIR",
        help="Generic --dump-textures directory list (labels derived from folder names)",
    )
    parser.add_argument(
        "--output",
        type=Path,
        metavar="DIR",
        help="Output catalog directory (creates shared_imoq/, <game>_only/, and manifest.json)",
    )
    parser.add_argument(
        "--copy-mode",
        choices=("copy", "hardlink", "manifest-only"),
        default="copy",
        help="How to populate output PNG folders (default: copy)",
    )
    parser.add_argument(
        "--verify-pack",
        type=Path,
        metavar="PACK_DIR",
        help="Validate an HD texture pack directory (hash prefixes, PNG integrity/alpha, collisions)",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        metavar="JSON",
        help="Optional catalog manifest.json reference for --verify-pack",
    )
    parser.add_argument(
        "--max-alpha-rows",
        type=int,
        default=256,
        help="Max scanlines to inspect per PNG for alpha classification (0 = full image; default: 256)",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Print verification report as JSON (with --verify-pack)",
    )
    args = parser.parse_args(argv)

    if args.verify_pack is not None:
        rep = verify_pack(args.verify_pack, manifest_path=args.manifest, max_alpha_rows=args.max_alpha_rows)
        if args.json:
            print(json.dumps(rep, indent=2))
        else:
            print_verify_report(rep)
        return 0 if rep["ok"] else 1

    if not args.input and not args.dirs:
        parser.error("Provide --input GAME=DIR ..., --dirs DIR ..., or --verify-pack PACK_DIR")
    if args.output is None:
        parser.error("--output DIR is required when building a texture catalog")

    inputs = parse_input_specs(args.input, args.dirs)
    manifest = build_catalog(
        inputs,
        args.output,
        copy_mode=args.copy_mode,
        max_alpha_rows=args.max_alpha_rows,
    )
    print_catalog_summary(manifest, args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
