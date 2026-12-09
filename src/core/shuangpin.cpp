#include "core/shuangpin.hpp"

#include <algorithm>
#include <cassert>

namespace flypy {

namespace {

inline constexpr auto kCanonicalPinyins = std::to_array<std::string_view>({
    "a", "ai", "an", "ang", "ao",
    "ba", "bai", "ban", "bang", "bao", "bei", "ben", "beng", "bi", "bian", "biang", "biao", "bie", "bin", "bing", "bo", "bong", "bu",
    "ca", "cai", "can", "cang", "cao", "ce", "cei", "cen", "ceng",
    "cha", "chai", "chan", "chang", "chao", "che", "chen", "cheng", "chi", "chong", "chou", "chu", "chua", "chuai", "chuan", "chuang", "chui", "chun", "chuo",
    "ci", "cong", "cou", "cu", "cuan", "cui", "cun", "cuo",
    "da", "dai", "dan", "dang", "dao", "de", "dei", "den", "deng", "di", "dia", "dian", "diao", "die", "ding", "diu", "dong", "dou", "du", "duan", "duang", "dui", "dun", "duo",
    "e", "ei", "en", "eng", "er",
    "fa", "fan", "fang", "fei", "fen", "feng", "fiao", "fo", "fou", "fu",
    "ga", "gai", "gan", "gang", "gao", "ge", "gei", "gen", "geng", "gong", "gou", "gu", "gua", "guai", "guan", "guang", "gui", "gun", "guo",
    "ha", "hai", "han", "hang", "hao", "he", "hei", "hen", "heng", "hong", "hou", "hu", "hua", "huai", "huan", "huang", "hui", "hun", "huo",
    "ji", "jia", "jian", "jiang", "jiao", "jie", "jin", "jing", "jiong", "jiu", "ju", "juan", "jue", "jun",
    "ka", "kai", "kan", "kang", "kao", "ke", "kei", "ken", "keng", "kong", "kou", "ku", "kua", "kuai", "kuan", "kuang", "kui", "kun", "kuo",
    "la", "lai", "lan", "lang", "lao", "le", "lei", "leng", "li", "lia", "lian", "liang", "liao", "lie", "lin", "ling", "liu", "lo", "long", "lou", "lu", "luan", "lun", "luo", "lv", "lve",
    "ma", "mai", "man", "mang", "mao", "me", "mei", "men", "meng", "mi", "mian", "miao", "mie", "min", "ming", "miu", "mo", "mou", "mu",
    "na", "nai", "nan", "nang", "nao", "ne", "nei", "nen", "neng", "ni", "nia", "nian", "niang", "niao", "nie", "nin", "ning", "niu", "nong", "nou", "nu", "nuan", "nun", "nuo", "nv", "nve",
    "o", "ou",
    "pa", "pai", "pan", "pang", "pao", "pei", "pen", "peng", "pi", "pian", "piao", "pie", "pin", "ping", "po", "pou", "pu",
    "qi", "qia", "qian", "qiang", "qiao", "qie", "qin", "qing", "qiong", "qiu", "qu", "quan", "que", "qun",
    "ran", "rang", "rao", "re", "ren", "reng", "ri", "rong", "rou", "ru", "rua", "ruan", "rui", "run", "ruo",
    "sa", "sai", "san", "sang", "sao", "se", "sen", "seng",
    "sha", "shai", "shan", "shang", "shao", "she", "shei", "shen", "sheng", "shi", "shou", "shu", "shua", "shuai", "shuan", "shuang", "shui", "shun", "shuo",
    "si", "song", "sou", "su", "suan", "sui", "sun", "suo",
    "ta", "tai", "tan", "tang", "tao", "te", "tei", "teng", "ti", "tian", "tiao", "tie", "ting", "tong", "tou", "tu", "tuan", "tui", "tun", "tuo",
    "wa", "wai", "wan", "wang", "wei", "wen", "weng", "wo", "wu",
    "xi", "xia", "xian", "xiang", "xiao", "xie", "xin", "xing", "xiong", "xiu", "xu", "xuan", "xue", "xun",
    "ya", "yan", "yang", "yao", "ye", "yi", "yin", "ying", "yo", "yong", "you", "yu", "yuan", "yue", "yun",
    "za", "zai", "zan", "zang", "zao", "ze", "zei", "zen", "zeng",
    "zha", "zhai", "zhan", "zhang", "zhao", "zhe", "zhei", "zhen", "zheng", "zhi", "zhong", "zhou", "zhu", "zhua", "zhuai", "zhuan", "zhuang", "zhui", "zhun", "zhuo",
    "zi", "zong", "zou", "zu", "zuan", "zui", "zun", "zuo",
});

consteval bool verify_sorted_pinyins() {
    for (std::size_t i = 1; i < kCanonicalPinyins.size(); ++i) {
        if (!(kCanonicalPinyins[i - 1] < kCanonicalPinyins[i])) {
            return false;
        }
    }
    return true;
}
static_assert(verify_sorted_pinyins(), "kCanonicalPinyins must be strictly sorted lexicographically");

constexpr char map_final_to_xiaohe(std::string_view fin) noexcept {
    if (fin == "a") return 'a';
    if (fin == "o" || fin == "uo") return 'o';
    if (fin == "e") return 'e';
    if (fin == "i") return 'i';
    if (fin == "u") return 'u';
    if (fin == "v" || fin == "ui") return 'v';
    if (fin == "iu") return 'q';
    if (fin == "ei") return 'w';
    if (fin == "uan") return 'r';
    if (fin == "ue" || fin == "ve") return 't';
    if (fin == "un") return 'y';
    if (fin == "ie") return 'p';
    if (fin == "ong" || fin == "iong") return 's';
    if (fin == "ai") return 'd';
    if (fin == "en") return 'f';
    if (fin == "eng") return 'g';
    if (fin == "ang") return 'h';
    if (fin == "an") return 'j';
    if (fin == "ing" || fin == "uai") return 'k';
    if (fin == "iang" || fin == "uang") return 'l';
    if (fin == "ou") return 'z';
    if (fin == "ia" || fin == "ua") return 'x';
    if (fin == "ao") return 'c';
    if (fin == "in") return 'b';
    if (fin == "iao") return 'n';
    if (fin == "ian") return 'm';
    return '\0';
}

constexpr std::array<char, 2> encode_canonical_constexpr(std::string_view py) noexcept {
    // 1. Zero-initial rules
    if (py == "a") return {'a', 'a'};
    if (py == "o") return {'o', 'o'};
    if (py == "e") return {'e', 'e'};
    if (py == "ai" || py == "ei" || py == "ao" || py == "ou" ||
        py == "er" || py == "an" || py == "en") {
        return {py[0], py[1]};
    }
    if (py == "ang") return {'a', 'h'};
    if (py == "eng") return {'e', 'g'};

    // 2. Consonant-initial + final
    char ini = '\0';
    std::string_view fin;
    if (py.starts_with("zh")) {
        ini = 'v';
        fin = py.substr(2);
    } else if (py.starts_with("ch")) {
        ini = 'i';
        fin = py.substr(2);
    } else if (py.starts_with("sh")) {
        ini = 'u';
        fin = py.substr(2);
    } else if (!py.empty()) {
        const char c = py[0];
        if (c != 'a' && c != 'e' && c != 'i' && c != 'o' && c != 'u' && c != 'v' &&
            c >= 'a' && c <= 'z') {
            ini = c;
            fin = py.substr(1);
        }
    }
    if (ini == '\0' || fin.empty()) {
        return {'\0', '\0'};
    }
    const char fk = map_final_to_xiaohe(fin);
    if (fk == '\0') {
        return {'\0', '\0'};
    }
    return {ini, fk};
}

struct CompiledShuangpinTables {
    std::array<SyllableInfo, kCanonicalPinyins.size()> infos{};
    // Each 2-key cell holds up to 2 SyllableIds (only 'lo' needs 2: {luo, lo})
    std::array<std::array<SyllableId, 2>, 26 * 26> pair_ids{};
    std::array<std::uint8_t, 26 * 26> pair_counts{};
    // Initial key -> list of SyllableIds
    std::array<std::array<SyllableId, 36>, 26> initial_buckets{};
    std::array<std::uint8_t, 26> initial_counts{};
};

consteval CompiledShuangpinTables build_compiled_tables() {
    CompiledShuangpinTables t{};

    auto find_id = [](std::string_view target) consteval -> SyllableId {
        for (std::size_t i = 0; i < kCanonicalPinyins.size(); ++i) {
            if (kCanonicalPinyins[i] == target) {
                return static_cast<SyllableId>(i);
            }
        }
        return kInvalidSyllable;
    };

    auto add_pair = [&](char c1, char c2, SyllableId id) consteval {
        const std::size_t cell = static_cast<std::size_t>(c1 - 'a') * 26 + static_cast<std::size_t>(c2 - 'a');
        const auto cnt = t.pair_counts[cell];
        for (std::uint8_t k = 0; k < cnt; ++k) {
            if (t.pair_ids[cell][k] == id) return;
        }
        t.pair_ids[cell][cnt] = id;
        t.pair_counts[cell] = static_cast<std::uint8_t>(cnt + 1);
    };

    for (std::size_t i = 0; i < kCanonicalPinyins.size(); ++i) {
        const auto py = kCanonicalPinyins[i];
        const auto code = encode_canonical_constexpr(py);
        t.infos[i] = SyllableInfo{
            .id = static_cast<SyllableId>(i),
            .pinyin = py,
            .flypy_key = code,
            .initial_key = code[0],
        };
        const std::size_t ib = static_cast<std::size_t>(code[0] - 'a');
        t.initial_buckets[ib][t.initial_counts[ib]++] = static_cast<SyllableId>(i);
    }

    // Put higher-frequency "luo" ahead of rare interjection "lo" in cell ('l', 'o')
    add_pair('l', 'o', find_id("luo"));
    add_pair('l', 'o', find_id("lo"));

    for (std::size_t i = 0; i < kCanonicalPinyins.size(); ++i) {
        add_pair(t.infos[i].flypy_key[0], t.infos[i].flypy_key[1], static_cast<SyllableId>(i));
    }

    // Non-colliding compatibility aliases (Rime double_pinyin_flypy compatible):
    // 1. jv/qv/xv/yv -> ju/qu/xu/yu
    add_pair('j', 'v', find_id("ju"));
    add_pair('q', 'v', find_id("qu"));
    add_pair('x', 'v', find_id("xu"));
    add_pair('y', 'v', find_id("yu"));
    // 2. 2-letter zero-initial derived codes: ad->ai, ew->ei, ac->ao, oz->ou, aj->an, ef->en
    add_pair('a', 'd', find_id("ai"));
    add_pair('e', 'w', find_id("ei"));
    add_pair('a', 'c', find_id("ao"));
    add_pair('o', 'z', find_id("ou"));
    add_pair('a', 'j', find_id("an"));
    add_pair('e', 'f', find_id("en"));

    return t;
}

inline constexpr CompiledShuangpinTables kTables = build_compiled_tables();

consteval bool verify_compiled_tables() {
    std::size_t multi_cells = 0;
    for (std::size_t i = 0; i < kTables.infos.size(); ++i) {
        if (kTables.infos[i].flypy_key[0] < 'a' || kTables.infos[i].flypy_key[0] > 'z') return false;
        if (kTables.infos[i].flypy_key[1] < 'a' || kTables.infos[i].flypy_key[1] > 'z') return false;
    }
    for (std::size_t cell = 0; cell < 26 * 26; ++cell) {
        if (kTables.pair_counts[cell] > 1) {
            ++multi_cells;
        }
    }
    // Confirm ('l', 'o') -> {luo, lo} is the SOLE multi-syllable 2-key pair across all 417 syllables!
    return multi_cells == 1 && kTables.pair_counts[('l' - 'a') * 26 + ('o' - 'a')] == 2;
}
static_assert(verify_compiled_tables(), "Xiaohe Shuangpin table invariant check failed");

[[nodiscard]] std::string normalize_pinyin_input(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 2);
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const auto b = static_cast<std::uint8_t>(raw[i]);
        if (b >= 'A' && b <= 'Z') {
            out.push_back(static_cast<char>(b - 'A' + 'a'));
        } else if (b >= 'a' && b <= 'z') {
            out.push_back(static_cast<char>(b));
        } else if (b == 0xC3u) {
            if (i + 1 >= raw.size()) return {};
            // UTF-8 'ü' (C3 BC) or 'Ü' (C3 9C)
            const auto b1 = static_cast<std::uint8_t>(raw[i + 1]);
            if (b1 != 0xBCu && b1 != 0x9Cu) return {};
            out.push_back('v');
            ++i;
        } else if (b == ':') {
            // u: notation -> v
            if (out.empty() || out.back() != 'u') return {};
            out.back() = 'v';
        } else {
            return {};
        }
    }

    if (out == "lue") return "lve";
    if (out == "nue") return "nve";
    if (out == "jv") return "ju";
    if (out == "qv") return "qu";
    if (out == "xv") return "xu";
    if (out == "yv") return "yu";
    if (out == "r") return "er";
    if (out == "n") return "en";
    if (out == "ng") return "eng";
    if (out == "m") return "mu";
    if (out == "hm") return "hen";
    if (out == "hng") return "heng";
    return out;
}

[[nodiscard]] std::size_t skip_apostrophes(std::string_view sv, std::size_t pos) noexcept {
    while (pos < sv.size() && sv[pos] == '\'') {
        ++pos;
    }
    return pos;
}

} // namespace

std::size_t ShuangpinTable::syllable_count() noexcept {
    return kTables.infos.size();
}

const SyllableInfo& ShuangpinTable::syllable_info(SyllableId id) noexcept {
    static constexpr SyllableInfo kInvalidInfo{
        .id = kInvalidSyllable,
        .pinyin = {},
        .flypy_key = {'\0', '\0'},
        .initial_key = '\0',
    };
    if (id >= kTables.infos.size()) {
        return kInvalidInfo;
    }
    return kTables.infos[id];
}

SyllableId ShuangpinTable::find_syllable(std::string_view full_pinyin) noexcept {
    const std::string norm = normalize_pinyin_input(full_pinyin);
    if (norm.empty()) return kInvalidSyllable;
    auto it = std::lower_bound(kCanonicalPinyins.begin(), kCanonicalPinyins.end(), std::string_view(norm));
    if (it != kCanonicalPinyins.end() && *it == norm) {
        return static_cast<SyllableId>(std::distance(kCanonicalPinyins.begin(), it));
    }
    return kInvalidSyllable;
}

std::expected<std::array<char, 2>, std::string_view>
ShuangpinTable::encode_pinyin(std::string_view full_pinyin) noexcept {
    const SyllableId id = find_syllable(full_pinyin);
    if (id == kInvalidSyllable) {
        return std::unexpected("Invalid Mandarin Pinyin syllable");
    }
    return kTables.infos[id].flypy_key;
}

std::span<const SyllableId> ShuangpinTable::decode_pair(char c1, char c2) noexcept {
    if (c1 >= 'A' && c1 <= 'Z') c1 = static_cast<char>(c1 - 'A' + 'a');
    if (c2 >= 'A' && c2 <= 'Z') c2 = static_cast<char>(c2 - 'A' + 'a');
    if (c1 < 'a' || c1 > 'z' || c2 < 'a' || c2 > 'z') {
        return {};
    }
    const std::size_t cell = static_cast<std::size_t>(c1 - 'a') * 26 + static_cast<std::size_t>(c2 - 'a');
    return std::span<const SyllableId>(kTables.pair_ids[cell].data(), kTables.pair_counts[cell]);
}

std::span<const SyllableId> ShuangpinTable::syllables_for_initial_key(char ini_key) noexcept {
    if (ini_key >= 'A' && ini_key <= 'Z') {
        ini_key = static_cast<char>(ini_key - 'A' + 'a');
    }
    if (ini_key < 'a' || ini_key > 'z') {
        return {};
    }
    const std::size_t idx = static_cast<std::size_t>(ini_key - 'a');
    return std::span<const SyllableId>(kTables.initial_buckets[idx].data(), kTables.initial_counts[idx]);
}

std::uint64_t ShuangpinTable::pack_abbrev_key(std::string_view code_or_initials) noexcept {
    std::uint64_t key = 0;
    std::size_t len = 0;
    for (char c : code_or_initials) {
        if (c == '\'') continue;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c < 'a' || c > 'z') return 0;
        if (len >= kMaxAbbrevLen) return 0;
        const std::uint64_t v = static_cast<std::uint64_t>(c - 'a' + 1); // 1..26
        key |= (v << (55 - len * 5));
        ++len;
    }
    if (len < 2) return 0;
    key |= (static_cast<std::uint64_t>(len) << 60);
    return key;
}

std::uint64_t ShuangpinTable::pack_syllable_initials(std::span<const SyllableId> syllables) noexcept {
    if (syllables.size() < 2 || syllables.size() > kMaxAbbrevLen) {
        return 0;
    }
    std::uint64_t key = (static_cast<std::uint64_t>(syllables.size()) << 60);
    for (std::size_t i = 0; i < syllables.size(); ++i) {
        const char ini = syllable_info(syllables[i]).initial_key;
        if (ini < 'a' || ini > 'z') return 0;
        const std::uint64_t v = static_cast<std::uint64_t>(ini - 'a' + 1);
        key |= (v << (55 - i * 5));
    }
    return key;
}

RawOffsetLattice ShuangpinTable::build_lattice(std::string_view raw_code) {
    RawOffsetLattice lat;
    lat.raw_len = raw_code.size();
    lat.start_pos = skip_apostrophes(raw_code, 0);
    lat.edges_from.resize(raw_code.size() + 1);

    auto lower_alpha = [](char c) noexcept -> char {
        if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
        return c;
    };

    lat.stripped_letters.reserve(raw_code.size());
    bool saw_internal_apostrophe = false;
    bool has_multi_letter_apostrophe_segment = false;
    std::size_t cur_seg_len = 0;
    for (std::size_t i = lat.start_pos; i < raw_code.size(); ++i) {
        const char raw_c = raw_code[i];
        if (raw_c == '\'') {
            if (cur_seg_len >= 2) {
                has_multi_letter_apostrophe_segment = true;
            }
            if (cur_seg_len > 0 && skip_apostrophes(raw_code, i + 1) < raw_code.size()) {
                saw_internal_apostrophe = true;
            }
            cur_seg_len = 0;
            continue;
        }
        const char c = lower_alpha(raw_c);
        if (c >= 'a' && c <= 'z') {
            lat.stripped_letters.push_back(c);
            ++cur_seg_len;
        } else {
            cur_seg_len = 0;
        }
    }
    if (saw_internal_apostrophe && cur_seg_len >= 2) {
        has_multi_letter_apostrophe_segment = true;
    }

    if (!(saw_internal_apostrophe && has_multi_letter_apostrophe_segment)) {
        lat.whole_word_abbrev_key = pack_abbrev_key(lat.stripped_letters);
    }

    for (std::size_t i = lat.start_pos; i < raw_code.size(); ++i) {
        const char c1 = lower_alpha(raw_code[i]);
        if (c1 < 'a' || c1 > 'z') continue;

        // 1. Standard 2-key Shuangpin edge (when next char is also alphabetic, not split by '\'')
        bool has_2key = false;
        if (i + 1 < raw_code.size()) {
            const char c2 = lower_alpha(raw_code[i + 1]);
            if (c2 >= 'a' && c2 <= 'z') {
                const auto syls = decode_pair(c1, c2);
                if (!syls.empty()) {
                    has_2key = true;
                    const std::size_t end_pos = skip_apostrophes(raw_code, i + 2);
                    for (SyllableId sid : syls) {
                        lat.edges_from[i].push_back(LatticeEdge{
                            .begin_pos = i,
                            .end_pos = end_pos,
                            .syllable_id = sid,
                            .initial_key = '\0',
                            .is_abbrev = false,
                        });
                    }
                }
            }
        }

        // 2. 1-key initial prefix edge:
        //    - Trailing incomplete single letter at end of input (e.g. "x" or "xnh")
        //    - Explicit apostrophe after single letter (e.g. "x'he", "x'h'u'pb", "w'm'd'j")
        //    - Invalid 2-key pair fallback at current cursor `start_pos` so single-char candidates always appear
        const std::size_t after_one = skip_apostrophes(raw_code, i + 1);
        const bool is_trailing_single = (after_one == raw_code.size());
        const bool has_explicit_sep = (i + 1 < raw_code.size() && raw_code[i + 1] == '\'');
        const bool invalid_pair_at_start = (i == lat.start_pos && !has_2key);

        if (is_trailing_single || has_explicit_sep || invalid_pair_at_start) {
            if (!syllables_for_initial_key(c1).empty()) {
                lat.edges_from[i].push_back(LatticeEdge{
                    .begin_pos = i,
                    .end_pos = after_one,
                    .syllable_id = kInvalidSyllable,
                    .initial_key = c1,
                    .is_abbrev = true,
                });
            }
        }
    }

    return lat;
}

std::string ShuangpinTable::format_preedit_code(std::string_view raw_code) {
    std::string out;
    out.reserve(raw_code.size() + raw_code.size() / 2 + 1);
    std::size_t i = skip_apostrophes(raw_code, 0);
    while (i < raw_code.size()) {
        if (!out.empty()) {
            out.push_back('\'');
        }
        if (i + 1 < raw_code.size() && raw_code[i + 1] != '\'' &&
            !decode_pair(raw_code[i], raw_code[i + 1]).empty()) {
            out.push_back(raw_code[i]);
            out.push_back(raw_code[i + 1]);
            i = skip_apostrophes(raw_code, i + 2);
        } else {
            out.push_back(raw_code[i]);
            i = skip_apostrophes(raw_code, i + 1);
        }
    }
    return out;
}

} // namespace flypy
