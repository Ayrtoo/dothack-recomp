#!/usr/bin/env python3
"""
Relocation-invariant MIPS signature matcher & hook locator for .hack//IMOQ (Europe PAL).
Matches INFECTION PAL's verified SDK extra stubs and CyberConnect2 engine hooks
against MUTATION (HACK.02E), OUTBREAK (HACK.03E), or QUARANTINE (HACK.04E),
plus PRG_PR/GCMN.PRG overlay hooks, and outputs verification details.
"""

from __future__ import annotations
import argparse
import json
import struct
from pathlib import Path

from build_pal_pipeline import ROOT, PROFILES_DIR, inspect_base_elf, parse_mwo3


_LO16_OPS = frozenset((9, 13, 32, 33, 35, 36, 37, 39, 40, 41, 43, 49, 55, 57, 63))
_GPR_RT_WRITE_OPS = frozenset((8, 9, 10, 11, 12, 13, 14, 24, 25, 26, 27, 30, 32, 33, 34, 35, 36, 37, 38, 39, 55))
_CALLER_SAVED_REGS = frozenset((1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 31))


def mask_insn(w: int, relax_regs: bool = False) -> int:
    op = w >> 26
    if op in (2, 3):  # J / JAL target
        return op << 26
    if op == 15:  # LUI imm
        return w & (0xFFE00000 if relax_regs else 0xFFFF0000)
    if op in _LO16_OPS:
        rs = (w >> 21) & 31
        # Mask GP-relative or LUI-paired low16 immediates; preserve small stack/struct offsets on $sp/$s*/$a*
        if rs == 28:
            return w & 0xFFFF0000
        imm = w & 0xFFFF
        simm = imm - 0x10000 if imm >= 0x8000 else imm
        if abs(simm) > 0x800:
            return w & 0xFFFF0000
    return w


def mask_stream(words: list[int], relax_regs: bool = False) -> list[int]:
    """Delay-slot-aware instruction masking that tracks LUI-loaded registers so
    small (<= 0x800) lo16 offsets on LUI-paired ops are masked accurately."""
    out: list[int] = []
    lui_regs: set[int] = set()
    pending_clear: str | None = None

    for w in words:
        op = w >> 26
        rs = (w >> 21) & 31
        rt = (w >> 16) & 31
        next_clear: str | None = None

        if op in (2, 3):  # J / JAL target
            masked = op << 26
            next_clear = "all" if op == 2 else "call"
        elif op == 15:  # LUI imm
            masked = w & (0xFFE00000 if relax_regs else 0xFFFF0000)
            if rt != 0:
                lui_regs.add(rt)
        elif op in _LO16_OPS:
            if rs == 28 or (rs in lui_regs and rs != 29):
                masked = w & 0xFFFF0000
            else:
                imm = w & 0xFFFF
                simm = imm - 0x10000 if imm >= 0x8000 else imm
                masked = (w & 0xFFFF0000) if abs(simm) > 0x800 else w
            if op in _GPR_RT_WRITE_OPS:
                lui_regs.discard(rt)
        else:
            masked = w
            if op == 0:  # SPECIAL
                funct = w & 0x3F
                if funct == 8:  # JR
                    next_clear = "all"
                elif funct == 9:  # JALR
                    rd = (w >> 11) & 31
                    lui_regs.discard(rd)
                    next_clear = "call"
                elif funct not in (12, 13, 15, 17, 19, 24, 25, 26, 27):
                    rd = (w >> 11) & 31
                    lui_regs.discard(rd)
            elif op == 1:  # REGIMM
                if rt in (16, 17, 18, 19):  # BLTZAL / BGEZAL / BLTZALL / BGEZALL
                    next_clear = "call"
            elif op == 28:  # MMI (R5900 SPECIAL2)
                rd = (w >> 11) & 31
                lui_regs.discard(rd)
            elif op in _GPR_RT_WRITE_OPS:
                lui_regs.discard(rt)
            elif op in (16, 17, 18) and rs in (0, 1, 2):  # MFCz / DMFCz / CFCz
                lui_regs.discard(rt)

        out.append(masked)

        # Apply deferred control-transfer register clobber AFTER its delay slot executes
        if pending_clear == "all":
            lui_regs.clear()
        elif pending_clear == "call":
            lui_regs.difference_update(_CALLER_SAVED_REGS)
        pending_clear = next_clear

    return out


def extract_func_words(buf: bytes, base_va: int, va: int, text_end: int, max_insns: int = 24) -> list[int]:
    words = []
    for k in range(max_insns):
        cur = va + k * 4
        if cur + 4 > text_end:
            break
        w = struct.unpack_from("<I", buf, cur - base_va)[0]
        words.append(w)
        if w == 0x03E00008 and k >= 1:
            if cur + 8 <= text_end:
                words.append(struct.unpack_from("<I", buf, cur + 4 - base_va)[0])
            break
    return words


def find_signature_matches(src_words: list[int], dst_words: list[int], dst_va0: int,
                           min_ratio: float = 1.0, hint_va: int | None = None,
                           dst_masked: list[int] | None = None) -> list[tuple[int, float]]:
    if not src_words:
        return []
    sig = mask_stream(src_words)
    slen = len(sig)
    if dst_masked is None:
        dst_masked = mask_stream(dst_words)
    s0 = sig[0]
    exact = []
    for i in range(0, len(dst_masked) - slen + 1):
        if dst_masked[i] == s0 and dst_masked[i:i + slen] == sig:
            exact.append((dst_va0 + i * 4, 1.0))
    if exact or min_ratio >= 1.0:
        if hint_va is not None:
            exact.sort(key=lambda x: abs(x[0] - hint_va))
        return exact

    # Fuzzy scan (only check positions where opcode of first 2 instructions match)
    op0 = sig[0] >> 26
    op1 = sig[1] >> 26 if slen > 1 else None
    best: list[tuple[int, float]] = []
    for i in range(0, len(dst_masked) - slen + 1):
        if (dst_masked[i] >> 26) != op0:
            continue
        if op1 is not None and (dst_masked[i + 1] >> 26) != op1:
            continue
        same = sum(1 for a, b in zip(sig, dst_masked[i:i + slen]) if a == b)
        ratio = same / slen
        if ratio >= min_ratio:
            best.append((dst_va0 + i * 4, ratio))
    best.sort(key=lambda x: (-x[1], abs(x[0] - (hint_va or x[0]))))
    return best[:5]


def analyze_game(game: str, game_dir: Path, base_elf_name: str, emit_profile: bool = False, disc_id: str = "", title: str = ""):
    inf_prof = json.loads((PROFILES_DIR / "infection.json").read_text(encoding="utf-8"))
    inf_base = inspect_base_elf(ROOT / inf_prof["game_dir"] / inf_prof["base_elf"])
    tgt_base = inspect_base_elf(game_dir / base_elf_name)

    inf_gcmn = parse_mwo3(ROOT / inf_prof["game_dir"] / "PRG_PR" / "GCMN.PRG")
    tgt_gcmn = parse_mwo3(game_dir / "PRG_PR" / "GCMN.PRG")

    print(f"================ SYMBOL REPORT: {game.upper()} ({base_elf_name}) ================")
    print(f"Base ELF:")
    print(f"  text=[0x{tgt_base['base_va']:08X}..0x{tgt_base['text_end']:08X}) init=[0x{tgt_base['init_start']:08X}..0x{tgt_base['init_end']:08X}) ctors={len(tgt_base['ctors'])}")
    print(f"  ovl=[0x{tgt_base['ovl_lo']:08X}..0x{tgt_base['ovl_hi']:08X}) gcmn_load=0x{tgt_gcmn['load']:08X} gcmn_text_end=0x{tgt_gcmn['load']+0x40+tgt_gcmn['text_sz']:08X}")
    print(f"  iSuspendThread: wrap={hex(tgt_base['isuspend_wrap_va']) if tgt_base['isuspend_wrap_va'] else None} -> sys38={hex(tgt_base['sys38_va']) if tgt_base['sys38_va'] else None}")

    tgt_base_words = list(struct.unpack_from(f"<{(tgt_base['text_end'] - tgt_base['base_va']) // 4}I", tgt_base["img"], 0))
    tgt_gcmn_words = list(struct.unpack_from(f"<{tgt_gcmn['text_sz'] // 4}I", tgt_gcmn["data"], 0x40))

    # 1. Match all 61 verified_extra_stubs
    print("\n--- Verified Extra SDK Stubs ---")
    matched_stubs = []
    missed_stubs = []
    for addr_s, name in inf_prof["verified_extra_stubs"]:
        src_va = int(addr_s, 16)
        wlist = extract_func_words(inf_base["img"], inf_base["base_va"], src_va, inf_base["text_end"], max_insns=20)
        hits = find_signature_matches(wlist, tgt_base_words, tgt_base["base_va"], min_ratio=1.0, hint_va=src_va)
        if not hits:
            hits = find_signature_matches(wlist, tgt_base_words, tgt_base["base_va"], min_ratio=0.75, hint_va=src_va)
        if hits:
            best_va, score = hits[0]
            delta = best_va - src_va
            amb = f" (+{len(hits)-1} other)" if len(hits) > 1 else ""
            tag = "EXACT" if score == 1.0 else f"FUZZY({score:.2f})"
            print(f"  [{tag:11s}] {name:26s} 0x{src_va:08X} -> 0x{best_va:08X} (delta={delta:+05X}){amb}")
            matched_stubs.append([f"0x{best_va:08X}", name])
        else:
            print(f"  [MISS       ] {name:26s} 0x{src_va:08X}")
            missed_stubs.append((src_va, name))

    print(f"Matched {len(matched_stubs)}/{len(inf_prof['verified_extra_stubs'])} extra stubs ({len(missed_stubs)} missed).")

    # 2. Match Base CyberConnect2 Hooks
    print("\n--- Base CyberConnect2 Hooks ---")
    base_hooks = [
        ("ccPerspectiveProjection", 0x00102180, 28),
        ("SetAnalogStick",          0x001025D0, 28),
        ("ccView::SetViewport",     0x00104D80, 28),
        ("ccView::SetOffset_parent",0x001051C0, 24),
        ("ccView::SetOffset",       0x001053F0, 28),
        ("ccSprite::DrawWrapper",   0x0015A5C0, 20),
        ("ccSprite::MakePacket",    0x0015A610, 32),
        ("damageSpriteWrapper_fn",  0x0015C570, 24),
    ]
    base_hook_res = {}
    for hname, src_va, n in base_hooks:
        wlist = extract_func_words(inf_base["img"], inf_base["base_va"], src_va, inf_base["text_end"], max_insns=n)
        hits = find_signature_matches(wlist, tgt_base_words, tgt_base["base_va"], min_ratio=1.0, hint_va=src_va)
        if not hits:
            hits = find_signature_matches(wlist, tgt_base_words, tgt_base["base_va"], min_ratio=0.70, hint_va=src_va)
        print(f"  {hname:26s} 0x{src_va:08X} -> {[(hex(a), round(s, 2)) for a, s in hits[:3]]}")
        if hits:
            base_hook_res[hname] = hits[0][0]

    # 3. Match gcmn.prg Hooks
    print("\n--- gcmn.prg Overlay Hooks ---")
    gcmn_delta_hint = tgt_gcmn["load"] - inf_gcmn["load"]
    gcmn_hooks = [
        ("WorldToScreen",      0x0042D7E0, 28),
        ("DamageNumbers",      0x0042DBE0, 28),
        ("DamageDrawCallSite", 0x0042DF40, 20),
        ("SpeechBubbleDraw",   0x0042E500, 28),
        ("MenuDimmer_sub",     0x00430310, 24),
        ("MenuDimmer_site",    0x00430DA0, 12),
    ]
    for hname, src_va, n in gcmn_hooks:
        wlist = extract_func_words(inf_gcmn["data"], inf_gcmn["load"], src_va,
                                   inf_gcmn["load"] + 0x40 + inf_gcmn["text_sz"], max_insns=n)
        hits = find_signature_matches(wlist, tgt_gcmn_words, tgt_gcmn["load"] + 0x40,
                                      min_ratio=1.0, hint_va=src_va + gcmn_delta_hint)
        if not hits:
            hits = find_signature_matches(wlist, tgt_gcmn_words, tgt_gcmn["load"] + 0x40,
                                          min_ratio=0.70, hint_va=src_va + gcmn_delta_hint)
        print(f"  {hname:26s} 0x{src_va:08X} -> {[(hex(a), round(s, 2)) for a, s in hits[:3]]}")

    # 4. Extract exact virtualWidthAddr from ccView::SetViewport (in INFECTION it loads 0x246A68 via LUI+LWC1)
    if "ccView::SetViewport" in base_hook_res:
        sv_va = base_hook_res["ccView::SetViewport"]
        print(f"\n--- Inspecting ccView::SetViewport @ 0x{sv_va:08X} for virtualWidthAddr & frame ---")
        lui = {}
        for k in range(0, 80):
            va = sv_va + k * 4
            w = struct.unpack_from("<I", tgt_base["img"], va - tgt_base["base_va"])[0]
            op = w >> 26
            rs, rt = (w >> 21) & 31, (w >> 16) & 31
            imm = w & 0xFFFF
            simm = imm - 0x10000 if imm >= 0x8000 else imm
            if op == 15:
                lui[rt] = (imm << 16, va)
            elif op == 49 and rs in lui and va - lui[rs][1] <= 32:  # lwc1
                addr = (lui[rs][0] + simm) & 0xFFFFFFFF
                if tgt_base["text_end"] <= addr < tgt_base["file_end"]:
                    fval = struct.unpack_from("<f", tgt_base["img"], addr - tgt_base["base_va"])[0]
                    print(f"  [lwc1 @ 0x{va:08X}] $f{rt} = *(float*)0x{addr:08X} = {fval}")
            elif op == 49 and rs == 28:  # lwc1 from $gp
                print(f"  [lwc1 @ 0x{va:08X}] $f{rt} = *(float*)($gp {simm:+#x})")
            if w == 0x03E00008 and k > 10:
                break

    # 5. Extract spriteLayerGpOffset & frame size from ccSprite::MakePacket
    if "ccSprite::MakePacket" in base_hook_res:
        sp_va = base_hook_res["ccSprite::MakePacket"]
        print(f"\n--- Inspecting ccSprite::MakePacket @ 0x{sp_va:08X} for stack frame & GP layer offset ---")
        for k in range(0, 64):
            va = sp_va + k * 4
            w = struct.unpack_from("<I", tgt_base["img"], va - tgt_base["base_va"])[0]
            op = w >> 26
            rs, rt = (w >> 21) & 31, (w >> 16) & 31
            imm = w & 0xFFFF
            simm = imm - 0x10000 if imm >= 0x8000 else imm
            if op == 9 and rs == 29 and rt == 29:
                print(f"  [0x{va:08X}] addiu $sp, $sp, {simm:+#x}")
            elif op == 63 and rs == 29 and rt == 31:
                print(f"  [0x{va:08X}] sd $ra, {simm:+#x}($sp)")
            elif op == 35 and rs == 28:
                print(f"  [0x{va:08X}] lw ${rt}, {simm:+#x}($gp)")

    if emit_profile:
        prof = {
            "game": game,
            "title": title or f".hack//{game.upper()} (PAL)",
            "disc_id": disc_id,
            "game_dir": f"game/{game}-pal",
            "base_elf": base_elf_name,
            "elf_out_dir": f"build/pal_elfs/{game}",
            "cfg_dir": f"config/pal/{game}",
            "gen_dir": f"generated/pal/{game}",
            "prg_subdir": "PRG_PR",
            "overlays": [
                {"ns": "ovl_demo", "prg": "DEMO.PRG"},
                {"ns": "ovl_toppage", "prg": "TOPPAGE.PRG"},
                {"ns": "ovl_desktop", "prg": "DESKTOP.PRG"},
                {"ns": "ovl_gcmn", "prg": "GCMN.PRG"},
            ],
            "verified_extra_stubs": matched_stubs,
            "extra_entry_points": [],
            "overlay_extra_entry_points": {},
            "skip": [],
        }
        out_p = PROFILES_DIR / f"{game}.json"
        out_p.write_text(json.dumps(prof, indent=2) + "\n", encoding="utf-8")
        print(f"\n[emit] Wrote initial profile -> {out_p} (VERIFY ALL FUZZY/MISSED STUBS BEFORE SHIPPING!)")


def main():
    parser = argparse.ArgumentParser(description="Match INFECTION PAL stubs & hooks onto MUTATION/OUTBREAK/QUARANTINE")
    parser.add_argument("game", choices=["mutation", "outbreak", "quarantine"])
    parser.add_argument("--emit-profile", action="store_true", help="Write matched stubs into pal_profiles/<game>.json")
    args = parser.parse_args()

    meta = {
        "mutation":   ("game/mutation-pal",   "HACK.02E", "SLES_524.67", ".hack//MUTATION (PAL)"),
        "outbreak":   ("game/outbreak-pal",   "HACK.03E", "SLES_524.69", ".hack//OUTBREAK (PAL)"),
        "quarantine": ("game/quarantine-pal", "HACK.04E", "SLES_524.68", ".hack//QUARANTINE (PAL)"),
    }
    gdir, elf, disc, title = meta[args.game]
    analyze_game(args.game, ROOT / gdir, elf, emit_profile=args.emit_profile, disc_id=disc, title=title)


if __name__ == "__main__":
    main()
