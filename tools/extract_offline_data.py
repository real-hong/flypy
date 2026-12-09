#!/usr/bin/env python3
"""
Offline lexicon, signed bigram, and 16x16 Regular bitmap fallback font generator for Flypy.

Reads host open-source data:
  - /usr/share/libime/sc.dict & /usr/share/libime/extb.dict (via libime_pinyindict -d)
  - /usr/lib64/libime/zh_CN.lm (KenLM v5 QUANT_ARRAY_TRIE binary language model)
  - /usr/share/fonts/google-noto-sans-cjk-vf-fonts/NotoSansCJK-VF.ttc (face_index 0x40002 Regular)
    via /usr/lib64/libfreetype.so.6

Outputs deterministic repository assets:
  - data/lexicon.tsv        (word \t pinyin \t log10_prob \t backoff_log10)
  - data/bigrams.tsv        (w1 \t w2 \t delta_log10)
  - data/fallback_font_16.bin (FF16 binary 16x16 monochrome glyph pack)
"""

from __future__ import annotations

import ctypes
import math
import mmap
import os
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
DATA_DIR = ROOT_DIR / "data"

SC_DICT_PATH = "/usr/share/libime/sc.dict"
EXTB_DICT_PATH = "/usr/share/libime/extb.dict"
ZH_LM_PATH = "/usr/lib64/libime/zh_CN.lm"
NOTO_TTC_PATH = "/usr/share/fonts/google-noto-sans-cjk-vf-fonts/NotoSansCJK-VF.ttc"
LIBFREETYPE_PATH = "/usr/lib64/libfreetype.so.6"

# Valid Mandarin syllable normalization map for interjections / erhua / ü spellings
SYLLABLE_NORM = {
    "r": "er",
    "n": "en",
    "ng": "eng",
    "m": "mu",
    "hm": "hen",
    "hng": "heng",
    "lue": "lve",
    "lüe": "lve",
    "lü": "lv",
    "nue": "nve",
    "nüe": "nve",
    "nü": "nv",
    "ju": "ju",
    "qu": "qu",
    "xu": "xu",
    "yu": "yu",
    "jv": "ju",
    "qv": "qu",
    "xv": "xu",
    "yv": "yu",
}

INITIALS = [
    "zh", "ch", "sh",
    "b", "p", "m", "f", "d", "t", "n", "l",
    "g", "k", "h", "j", "q", "x", "r", "z", "c", "s", "y", "w",
]

VALID_FINALS = {
    "a", "o", "e", "i", "u", "v",
    "ai", "ei", "ao", "ou", "er", "an", "en", "ang", "eng", "ong",
    "ia", "ie", "iao", "iu", "ian", "in", "iang", "ing", "iong",
    "ua", "uo", "uai", "ui", "uan", "un", "uang",
    "ue", "ve",
}

ZERO_INITIAL_SYLLABLES = {
    "a", "o", "e",
    "ai", "ei", "ao", "ou", "er", "an", "en",
    "ang", "eng",
}


def is_valid_pinyin_syllable(syl: str) -> bool:
    if syl in ZERO_INITIAL_SYLLABLES:
        return True
    for ini in INITIALS:
        if syl.startswith(ini):
            fin = syl[len(ini):]
            if fin in VALID_FINALS:
                return True
            break
    return False


def is_cjk_codepoint(cp: int) -> bool:
    return (
        cp == 0x3007  # 〇
        or (0x3400 <= cp <= 0x4DBF)    # Ext A
        or (0x4E00 <= cp <= 0x9FFF)    # URO
        or (0xF900 <= cp <= 0xFAFF)    # Compat
        or (0x20000 <= cp <= 0x323AF)  # Ext B..I
    )


def is_pure_cjk_word(word: str) -> bool:
    return len(word) > 0 and all(is_cjk_codepoint(ord(ch)) for ch in word)


def enumerate_gb2312_chars() -> set[str]:
    chars: set[str] = set()
    for row in range(16, 88):
        for col in range(1, 95):
            if row == 55 and col > 89:
                continue
            raw = bytes([0xA0 + row, 0xA0 + col])
            chars.add(raw.decode("gb2312"))
    assert len(chars) == 6763, f"Expected 6763 GB2312 chars, got {len(chars)}"
    return chars


def dump_libime_dict(dict_path: str) -> list[tuple[str, str, float]]:
    proc = subprocess.run(
        ["/usr/bin/libime_pinyindict", "-d", dict_path, "/dev/stdout"],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    entries: list[tuple[str, str, float]] = []
    for line in proc.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) != 3:
            continue
        word, raw_py, raw_cost = parts
        if not is_pure_cjk_word(word):
            continue
        syls = raw_py.lower().split("'")
        if len(syls) != len(word):
            continue
        norm_syls: list[str] = []
        ok = True
        for s in syls:
            s = SYLLABLE_NORM.get(s, s)
            if not is_valid_pinyin_syllable(s):
                ok = False
                break
            norm_syls.append(s)
        if not ok:
            continue
        entries.append((word, "'".join(norm_syls), float(raw_cost)))
    return entries


def parse_kenlm_quant_array_trie(lm_path: str):
    """
    Decodes /usr/lib64/libime/zh_CN.lm (KenLM format v5 QUANT_ARRAY_TRIE, order=3).
    Returns:
      vocab: list[str]
      word_to_id: dict[str, int]
      uni_probs: list[float]
      uni_backoffs: list[float]
      uni_next: list[int]
      bi_prob_tab: tuple[float, ...]
      mm_bytes: mmap.mmap (kept open for fast bigram extraction)
      bi_data_offset: int
    """
    t0 = time.perf_counter()
    f = open(lm_path, "rb")
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    size = len(mm)

    magic = mm[:48]
    if b"mmap lm http://kheafield.com/code format version 5" not in mm[:64]:
        raise RuntimeError(f"Unexpected KenLM header in {lm_path}: {magic!r}")

    n_uni, n_bi, n_tri = struct.unpack_from("<QQQ", mm, 108)
    print(f"[KenLM] counts: n_uni={n_uni}, n_bi={n_bi}, n_tri={n_tri}")

    # Locate '<unk>\x00' start of null-delimited vocabulary at tail of file
    unk_marker = b"<unk>\x00"
    vocab_offset = mm.find(unk_marker, size - 4_000_000)
    if vocab_offset < 0:
        raise RuntimeError("Could not find <unk> vocabulary table in zh_CN.lm")

    raw_vocab = mm[vocab_offset:size]
    if raw_vocab.endswith(b"\x00"):
        raw_vocab = raw_vocab[:-1]
    vocab_bytes = raw_vocab.split(b"\x00")
    if len(vocab_bytes) != n_uni:
        raise RuntimeError(f"Vocab count mismatch: {len(vocab_bytes)} vs n_uni={n_uni}")

    vocab = [b.decode("utf-8", errors="replace") for b in vocab_bytes]
    word_to_id = {w: idx for idx, w in enumerate(vocab)}

    # Quantization tables sit immediately after 144B header + n_uni * 8B hash lookup table
    quant_offset = 144 + n_uni * 8
    q_hdr = struct.unpack_from("<8B", mm, quant_offset)
    bi_prob_bits, bi_bo_bits = q_hdr[1], q_hdr[2]
    n_bi_prob = 1 << bi_prob_bits
    n_bi_bo = 1 << bi_bo_bits
    bi_prob_tab = struct.unpack_from(f"<{n_bi_prob}f", mm, quant_offset + 8)
    bi_bo_off = quant_offset + 8 + 4 * n_bi_prob
    tri_prob_off = bi_bo_off + 4 * n_bi_bo
    n_tri_prob = 1 << 4
    uni_offset = tri_prob_off + 4 * n_tri_prob

    uni_probs = [0.0] * (n_uni + 1)
    uni_backoffs = [0.0] * (n_uni + 1)
    uni_next = [0] * (n_uni + 1)
    off = uni_offset
    for i in range(n_uni + 1):
        p, bo, nxt = struct.unpack_from("<ffQ", mm, off)
        uni_probs[i] = p
        uni_backoffs[i] = bo
        uni_next[i] = nxt
        off += 16

    assert uni_next[n_uni] == n_bi, f"Expected uni_next[n_uni]={n_bi}, got {uni_next[n_uni]}"

    # After unigram array lies ArrayBhiksha header for bigram->trigram pointers:
    # Verify exact bi_data_offset by locating where n_bi * 31 bits fit cleanly or reading ArrayBhiksha count
    # ArrayBhiksha stores: uint8 version/inline, uint64 max_offset, uint64 table_len, ...
    # Let's cross-check against known bigram (跑 -> 得) so offset is 100% self-verifying!
    # KenLM allocates (n_uni + 2) Unigram records (16B extra sentinel), followed by
    # 7-byte ArrayBhiksha header and ((n_tri >> 4) + 2) uint64_t block offsets:
    # 31-bit bigram record = 19b word_id + 4b bo_q + 4b prob_q + 4b bhiksha_inline_low
    bhiksha_entries = (n_tri >> 4) + 2
    bi_data_offset = off + 16 + 7 + bhiksha_entries * 8

    # Self-test known bigram transition (跑 -> 得) vs (跑 -> 的)
    id_pao = word_to_id["跑"]
    id_de = word_to_id["得"]
    id_di = word_to_id["的"]

    def lookup_bi(w1: int, w2: int) -> float | None:
        beg, end = uni_next[w2], uni_next[w2 + 1]
        lo, hi = beg, end
        while lo < hi:
            mid = (lo + hi) >> 1
            bit_off = mid * 31
            raw = struct.unpack_from("<Q", mm, bi_data_offset + (bit_off >> 3))[0] >> (bit_off & 7)
            cur_w1 = raw & 0x7FFFF
            if cur_w1 < w1:
                lo = mid + 1
            elif cur_w1 > w1:
                hi = mid
            else:
                pr_q = (raw >> 23) & 0xF
                return bi_prob_tab[pr_q]
        return None

    p_de_given_pao = lookup_bi(id_pao, id_de)
    p_di_given_pao = lookup_bi(id_pao, id_di)
    assert p_de_given_pao is not None and p_di_given_pao is not None, "Self-test bigram lookup failed!"
    delta_pao_de = p_de_given_pao - uni_probs[id_de]
    delta_pao_di = p_di_given_pao - uni_probs[id_di]
    assert delta_pao_de > 1.0 and delta_pao_di < -0.2, (
        f"Unexpected KenLM self-test deltas: 跑->得={delta_pao_de}, 跑->的={delta_pao_di}"
    )

    dt = time.perf_counter() - t0
    print(
        f"[KenLM] Loaded & self-verified in {dt:.2f}s "
        f"(bi_data_offset={bi_data_offset}, 跑->得={delta_pao_de:+.3f}, 跑->的={delta_pao_di:+.3f})"
    )
    return f, mm, vocab, word_to_id, uni_probs, uni_backoffs, uni_next, bi_prob_tab, bi_data_offset


# FreeType ctypes wrapper for NotoSansCJK-VF.ttc face_index=0x40002 Regular monochrome rasterization
class FT_Vector(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]


class FT_Bitmap(ctypes.Structure):
    _fields_ = [
        ("rows", ctypes.c_uint),
        ("width", ctypes.c_uint),
        ("pitch", ctypes.c_int),
        ("buffer", ctypes.POINTER(ctypes.c_ubyte)),
        ("num_grays", ctypes.c_ushort),
        ("pixel_mode", ctypes.c_ubyte),
        ("palette_mode", ctypes.c_ubyte),
        ("palette", ctypes.c_void_p),
    ]


class FT_Glyph_Metrics(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_long),
        ("height", ctypes.c_long),
        ("horiBearingX", ctypes.c_long),
        ("horiBearingY", ctypes.c_long),
        ("horiAdvance", ctypes.c_long),
        ("vertBearingX", ctypes.c_long),
        ("vertBearingY", ctypes.c_long),
        ("vertAdvance", ctypes.c_long),
    ]


class FT_Outline(ctypes.Structure):
    _fields_ = [
        ("n_contours", ctypes.c_short),
        ("n_points", ctypes.c_short),
        ("points", ctypes.c_void_p),
        ("tags", ctypes.c_void_p),
        ("contours", ctypes.c_void_p),
        ("flags", ctypes.c_int),
    ]


class FT_GlyphSlotRec(ctypes.Structure):
    pass


FT_GlyphSlotRec._fields_ = [
    ("library", ctypes.c_void_p),
    ("face", ctypes.c_void_p),
    ("next", ctypes.c_void_p),
    ("glyph_index", ctypes.c_uint),
    ("generic_data", ctypes.c_void_p),
    ("generic_finalizer", ctypes.c_void_p),
    ("metrics", FT_Glyph_Metrics),
    ("linearHoriAdvance", ctypes.c_long),
    ("linearVertAdvance", ctypes.c_long),
    ("advance", FT_Vector),
    ("format", ctypes.c_uint),
    ("bitmap", FT_Bitmap),
    ("bitmap_left", ctypes.c_int),
    ("bitmap_top", ctypes.c_int),
    ("outline", FT_Outline),
]


class FT_FaceRec(ctypes.Structure):
    _fields_ = [
        ("num_faces", ctypes.c_long),
        ("face_index", ctypes.c_long),
        ("face_flags", ctypes.c_long),
        ("style_flags", ctypes.c_long),
        ("num_glyphs", ctypes.c_long),
        ("family_name", ctypes.c_char_p),
        ("style_name", ctypes.c_char_p),
        ("num_fixed_sizes", ctypes.c_int),
        ("available_sizes", ctypes.c_void_p),
        ("num_charmaps", ctypes.c_int),
        ("charmaps", ctypes.c_void_p),
        ("generic_data", ctypes.c_void_p),
        ("generic_finalizer", ctypes.c_void_p),
        ("bbox_xMin", ctypes.c_long),
        ("bbox_yMin", ctypes.c_long),
        ("bbox_xMax", ctypes.c_long),
        ("bbox_yMax", ctypes.c_long),
        ("units_per_EM", ctypes.c_ushort),
        ("ascender", ctypes.c_short),
        ("descender", ctypes.c_short),
        ("height", ctypes.c_short),
        ("max_advance_width", ctypes.c_short),
        ("max_advance_height", ctypes.c_short),
        ("underline_position", ctypes.c_short),
        ("underline_thickness", ctypes.c_short),
        ("glyph", ctypes.POINTER(FT_GlyphSlotRec)),
    ]


class NotoRegularRasterizer:
    FT_LOAD_RENDER = 1 << 2
    FT_LOAD_MONOCHROME = 1 << 12
    FT_LOAD_TARGET_MONO = (2 & 15) << 16

    def __init__(self, font_path: str):
        self.ft = ctypes.CDLL(LIBFREETYPE_PATH)
        self.lib = ctypes.c_void_p()
        if self.ft.FT_Init_FreeType(ctypes.byref(self.lib)) != 0:
            raise RuntimeError("FT_Init_FreeType failed")
        self.face = ctypes.POINTER(FT_FaceRec)()
        # Named instance 4 = Regular on SC face 2 -> 0x40002
        rc = self.ft.FT_New_Face(
            self.lib,
            font_path.encode("utf-8"),
            ctypes.c_long(0x40002),
            ctypes.byref(self.face),
        )
        if rc != 0:
            raise RuntimeError(f"FT_New_Face failed with code {rc}")
        fam = self.face.contents.family_name.decode("utf-8", errors="replace")
        sty = self.face.contents.style_name.decode("utf-8", errors="replace")
        print(f"[FreeType] Loaded '{fam}' style='{sty}' (face_index=0x40002)")
        if self.ft.FT_Set_Pixel_Sizes(self.face, 0, 16) != 0:
            raise RuntimeError("FT_Set_Pixel_Sizes(16) failed")
        self.ft.FT_Get_Char_Index.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        self.ft.FT_Get_Char_Index.restype = ctypes.c_uint
        self.ft.FT_Load_Glyph.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int32]
        self.ft.FT_Load_Glyph.restype = ctypes.c_int

    def has_codepoint(self, cp: int) -> bool:
        return self.ft.FT_Get_Char_Index(self.face, cp) != 0

    def render_16x16(self, cp: int) -> tuple[int, list[int]] | None:
        gidx = self.ft.FT_Get_Char_Index(self.face, cp)
        if gidx == 0 and cp != 0x20:
            return None
        flags = self.FT_LOAD_RENDER | self.FT_LOAD_MONOCHROME | self.FT_LOAD_TARGET_MONO
        if self.ft.FT_Load_Glyph(self.face, gidx, flags) != 0:
            return None
        slot = self.face.contents.glyph.contents
        bmp = slot.bitmap
        adv = max(8, min(16, int((slot.advance.x + 32) >> 6)))
        if cp >= 0x2E80:
            adv = 16
        elif cp < 0x80:
            adv = 8

        rows_out = [0] * 16
        if bmp.rows == 0 or bmp.width == 0:
            return adv, rows_out

        y0 = 14 - int(slot.bitmap_top)
        if y0 + int(bmp.rows) > 16:
            y0 = max(0, 16 - int(bmp.rows))
        if y0 < 0:
            y0 = 0

        x0 = int(slot.bitmap_left)
        if x0 + int(bmp.width) > adv:
            x0 = max(0, adv - int(bmp.width))
        if x0 < 0:
            x0 = 0

        pitch = abs(int(bmp.pitch))
        for r in range(int(bmp.rows)):
            dy = y0 + r
            if not (0 <= dy < 16):
                continue
            row_mask = 0
            base = r * pitch
            for c in range(int(bmp.width)):
                dx = x0 + c
                if not (0 <= dx < 16):
                    continue
                if bmp.pixel_mode == 1:  # FT_PIXEL_MODE_MONO (1-bit MSB)
                    byte_val = bmp.buffer[base + (c >> 3)]
                    bit = (byte_val >> (7 - (c & 7))) & 1
                else:
                    bit = 1 if bmp.buffer[base + c] >= 96 else 0
                if bit:
                    row_mask |= 1 << (15 - dx)
            rows_out[dy] |= row_mask
        return adv, rows_out


def main() -> None:
    t_start = time.perf_counter()
    DATA_DIR.mkdir(parents=True, exist_ok=True)

    gb2312_set = enumerate_gb2312_chars()
    raster = NotoRegularRasterizer(NOTO_TTC_PATH)

    print("[Dict] Dumping sc.dict and extb.dict...")
    sc_entries = dump_libime_dict(SC_DICT_PATH)
    extb_entries = dump_libime_dict(EXTB_DICT_PATH)
    print(f"[Dict] sc.dict valid={len(sc_entries)}, extb.dict valid={len(extb_entries)}")

    (
        lm_file,
        mm,
        vocab,
        word_to_id,
        uni_probs,
        uni_backoffs,
        uni_next,
        bi_prob_tab,
        bi_data_offset,
    ) = parse_kenlm_quant_array_trie(ZH_LM_PATH)

    # Identify all corpus-attested 1-char CJK words in zh_CN.lm covered by NotoSansCJK
    lm_single_chars: set[str] = set()
    for w in vocab:
        if len(w) == 1 and is_cjk_codepoint(ord(w)) and raster.has_codepoint(ord(w)):
            lm_single_chars.add(w)

    extb_noto_singles: set[str] = set()
    for w, _py, _cost in extb_entries:
        if len(w) == 1 and raster.has_codepoint(ord(w)):
            extb_noto_singles.add(w)

    required_singles = gb2312_set | lm_single_chars | extb_noto_singles
    print(
        f"[CharSet] GB2312={len(gb2312_set)}, LM_1char={len(lm_single_chars)}, "
        f"ExtB_in_Noto={len(extb_noto_singles)} -> Union={len(required_singles)}"
    )

    # Merge (word, pinyin) -> best dict_pron_cost
    # Keep:
    #   - All single characters in required_singles (plus common BMP chars in sc.dict covered by Noto)
    #   - Top multi-character words ranked by LM unigram score (up to ~95,000 multi-char words)
    UNK_UNI_PROB = -6.80
    EXTB_RARE_PROB = -7.20
    DEFAULT_BACKOFF = -0.15

    single_candidates: dict[tuple[str, str], tuple[float, float]] = {}
    multi_raw: dict[tuple[str, str], tuple[float, float]] = {}

    for is_extb, entries in ((False, sc_entries), (True, extb_entries)):
        for word, py, pron_cost in entries:
            wid = word_to_id.get(word)
            if wid is not None:
                base_prob = uni_probs[wid]
                bo = uni_backoffs[wid]
            else:
                base_prob = EXTB_RARE_PROB if is_extb else UNK_UNI_PROB
                bo = DEFAULT_BACKOFF

            total_prob = base_prob + pron_cost
            key = (word, py)
            if len(word) == 1:
                if word in required_singles or (not is_extb and raster.has_codepoint(ord(word))):
                    prev = single_candidates.get(key)
                    if prev is None or total_prob > prev[0]:
                        single_candidates[key] = (total_prob, bo)
            else:
                # Filter out super-long obscure 9+ char phrases unless in LM
                if len(word) > 8:
                    continue
                if wid is None and len(word) > 4:
                    continue
                prev = multi_raw.get(key)
                if prev is None or total_prob > prev[0]:
                    multi_raw[key] = (total_prob, bo)

    # Inject domain-essential compound words not present as single tokens in sc.dict
    domain_phrases = [
        ("小鹤", "xiao'he", -4.40, -0.20),
        ("双拼", "shuang'pin", -4.40, -0.20),
        ("小鹤双拼", "xiao'he'shuang'pin", -3.75, -0.25),
        ("小鹤音形", "xiao'he'yin'xing", -4.25, -0.25),
        ("双拼输入法", "shuang'pin'shu'ru'fa", -4.05, -0.25),
        ("小鹤输入法", "xiao'he'shu'ru'fa", -4.15, -0.25),
        ("人工智能", "ren'gong'zhi'neng", -3.55, -0.25),
        ("我爱中国", "wo'ai'zhong'guo", -3.85, -0.25),
        ("你好世界", "ni'hao'shi'jie", -4.10, -0.25),
        ("再试一次", "zai'shi'yi'ci", -4.05, -0.25),
        ("中华人民共和国", "zhong'hua'ren'min'gong'he'guo", -3.65, -0.25),
    ]
    for w, py, prob, bo in domain_phrases:
        prev = multi_raw.get((w, py))
        if prev is None or prob > prev[0]:
            multi_raw[(w, py)] = (prob, bo)

    # Select top 88,000 multi-character (word, pinyin) entries by probability
    MAX_MULTI_ENTRIES = 88_000
    sorted_multi = sorted(multi_raw.items(), key=lambda kv: kv[1][0], reverse=True)[:MAX_MULTI_ENTRIES]

    # Verify 100% GB2312 single-char coverage
    covered_singles = {w for (w, _py) in single_candidates}
    missing_gb = gb2312_set - covered_singles
    if missing_gb:
        raise RuntimeError(f"Missing {len(missing_gb)} GB2312 chars in lexicon: {sorted(missing_gb)[:10]}")

    # Check key ExtB / late-BMP chars
    must_have_chars = ["鿏", "𫫇", "𫓧", "𩽾", "𩾌", "𠅤", "𫸩", "咯"]
    for ch in must_have_chars:
        if ch not in covered_singles:
            raise RuntimeError(f"Required test char {ch!r} (U+{ord(ch):04X}) missing from lexicon singles!")

    # Combine singles + top multi-char entries and write data/lexicon.tsv
    all_lexicon: list[tuple[str, str, float, float]] = []
    for (w, py), (prob, bo) in single_candidates.items():
        all_lexicon.append((w, py, prob, bo))
    for (w, py), (prob, bo) in sorted_multi:
        all_lexicon.append((w, py, prob, bo))

    # Deterministic sort: by pinyin, then descending prob, then word
    all_lexicon.sort(key=lambda item: (item[1], -item[2], item[0]))

    lexicon_words: set[str] = {item[0] for item in all_lexicon}
    lexicon_path = DATA_DIR / "lexicon.tsv"
    with open(lexicon_path, "w", encoding="utf-8") as out:
        for w, py, prob, bo in all_lexicon:
            out.write(f"{w}\t{py}\t{prob:.4f}\t{bo:.4f}\n")

    print(
        f"[Lexicon] Wrote {len(all_lexicon)} entries "
        f"(unique singles={len(covered_singles)}, multi={len(sorted_multi)}) -> {lexicon_path}"
    )

    # Extract Top-200,000 signed bigrams from KenLM v5 QUANT_ARRAY_TRIE
    # Filter to w1, w2 both present in lexicon_words, |delta| >= 0.25,
    # ranked by 10^(0.7 * joint_log10) * |delta|
    print("[Bigram] Scanning 4.79M KenLM bigrams for Top-200,000 signed transitions...")
    t_bi = time.perf_counter()
    valid_lm_ids = [False] * len(vocab)
    for w in lexicon_words:
        wid = word_to_id.get(w)
        if wid is not None:
            valid_lm_ids[wid] = True

    candidate_bigrams: list[tuple[float, int, int, float]] = []
    unpack_u64 = struct.Struct("<Q").unpack_from
    n_uni = len(vocab)

    for w2_id in range(1, n_uni):
        if not valid_lm_ids[w2_id]:
            continue
        beg = uni_next[w2_id]
        end = uni_next[w2_id + 1]
        if beg == end:
            continue
        p_w2 = uni_probs[w2_id]
        for idx in range(beg, end):
            bit_off = idx * 31
            raw = unpack_u64(mm, bi_data_offset + (bit_off >> 3))[0] >> (bit_off & 7)
            w1_id = raw & 0x7FFFF
            if not valid_lm_ids[w1_id]:
                continue
            pr_q = (raw >> 23) & 0xF
            p_w2_given_w1 = bi_prob_tab[pr_q]
            delta = p_w2_given_w1 - p_w2
            abs_d = abs(delta)
            if abs_d < 0.25:
                continue
            joint_log10 = uni_probs[w1_id] + p_w2_given_w1
            # Joint-probability-tempered mutual information importance score
            importance = math.pow(10.0, 0.7 * max(-15.0, joint_log10)) * abs_d
            candidate_bigrams.append((importance, w1_id, w2_id, delta))

    print(f"[Bigram] Filtered {len(candidate_bigrams)} significant bigrams in {time.perf_counter() - t_bi:.2f}s")
    candidate_bigrams.sort(key=lambda x: x[0], reverse=True)
    top_bigrams = candidate_bigrams[:200_000]

    # Sort deterministically by (w1, w2)
    top_bigrams_resolved = sorted(
        ((vocab[w1], vocab[w2], delta) for (_imp, w1, w2, delta) in top_bigrams),
        key=lambda x: (x[0], x[1]),
    )

    # Sanity-check key disambiguation bigrams made the Top-200k cut!
    bi_map = {(w1, w2): d for (w1, w2, d) in top_bigrams_resolved}
    for pair in [("跑", "得"), ("跑", "的"), ("得", "快"), ("再", "试"), ("做", "决定")]:
        if pair not in bi_map:
            raise RuntimeError(f"Key disambiguation bigram {pair} missed Top-200k cut!")
        print(f"  [Verify Bigram] {pair[0]} -> {pair[1]}: delta = {bi_map[pair]:+.3f}")

    bigrams_path = DATA_DIR / "bigrams.tsv"
    with open(bigrams_path, "w", encoding="utf-8") as out:
        for w1, w2, delta in top_bigrams_resolved:
            out.write(f"{w1}\t{w2}\t{delta:.3f}\n")
    print(f"[Bigram] Wrote {len(top_bigrams_resolved)} signed bigrams -> {bigrams_path}")

    mm.close()
    lm_file.close()

    # Build 16x16 Regular monochrome fallback font pack:
    # Include:
    #   - Printable ASCII 0x20..0x7E
    #   - Full-width punctuation & common symbols
    #   - Every single unique character appearing anywhere in lexicon_words that Noto covers!
    font_codepoints: set[int] = set(range(0x20, 0x7F))
    punct_chars = (
        "，。？！；：、“”‘’（）【】《》—…￥·～〈〉「」『』〖〗"
        "＋－×÷＝≠≤≥％‰°℃±←→↑↓■□▲△●○★☆│─┌┐└┘├┤┬┴┼"
    )
    for ch in punct_chars:
        font_codepoints.add(ord(ch))
    # Prioritize all required_singles + any other lexicon characters up to ~9,600 total glyphs
    for ch in required_singles:
        font_codepoints.add(ord(ch))
    for w in covered_singles:
        if len(font_codepoints) < 9800:
            font_codepoints.add(ord(w))

    sorted_cps = sorted(font_codepoints)
    glyph_records: list[tuple[int, int, list[int]]] = []
    empty_nonspace = 0
    for cp in sorted_cps:
        res = raster.render_16x16(cp)
        if res is None:
            continue
        adv, rows_bits = res
        if cp != 0x20 and all(r == 0 for r in rows_bits):
            empty_nonspace += 1
            continue
        glyph_records.append((cp, adv, rows_bits))

    if empty_nonspace > 0:
        print(f"[Font] Skipped {empty_nonspace} blank unmapped non-space codepoints")

    # Verify 100% of GB2312 + must_have_chars are present and non-empty in glyph_records
    rendered_set = {cp for (cp, _adv, _rows) in glyph_records}
    for ch in gb2312_set:
        if ord(ch) not in rendered_set:
            raise RuntimeError(f"GB2312 char {ch!r} missing from fallback_font_16.bin!")
    for ch in must_have_chars + ["国", "鹤", "小", "双", "拼"]:
        if ord(ch) not in rendered_set:
            raise RuntimeError(f"Must-have char {ch!r} missing from fallback_font_16.bin!")

    # Write FF16 binary format (16-byte aligned header + 8B index[N] + 32B bitmap[N])
    font_bin_path = DATA_DIR / "fallback_font_16.bin"
    with open(font_bin_path, "wb") as fb:
        fb.write(struct.pack("<4sIII", b"FF16", 1, len(glyph_records), 0))
        for cp, adv, _rows in glyph_records:
            fb.write(struct.pack("<IHH", cp, adv, 0))
        for _cp, _adv, rows_bits in glyph_records:
            fb.write(struct.pack("<16H", *rows_bits))

    print(
        f"[Font] Wrote {len(glyph_records)} 16x16 Regular glyphs "
        f"({font_bin_path.stat().st_size / 1024:.1f} KB) -> {font_bin_path} "
        f"in {time.perf_counter() - t_start:.2f}s total."
    )


if __name__ == "__main__":
    main()
