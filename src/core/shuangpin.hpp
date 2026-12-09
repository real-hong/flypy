#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace flypy {

using SyllableId = std::uint16_t;
inline constexpr SyllableId kInvalidSyllable = 0xFFFFu;
inline constexpr std::size_t kMaxAbbrevLen = 8;

struct SyllableInfo {
    SyllableId id = kInvalidSyllable;
    std::string_view pinyin;          // Canonical normalized pinyin, e.g. "shuang", "lve"
    std::array<char, 2> flypy_key{};  // 2-key Xiaohe Shuangpin code, e.g. {'u', 'l'}
    char initial_key = '\0';          // flypy_key[0], e.g. 'u' for "sh*"
};

struct LatticeEdge {
    std::size_t begin_pos = 0;        // Byte index in raw_input
    std::size_t end_pos = 0;          // Next byte index in raw_input (after absorbing trailing '\'')
    SyllableId syllable_id = kInvalidSyllable; // Valid when !is_abbrev
    char initial_key = '\0';          // Valid when is_abbrev ('a'..'z')
    bool is_abbrev = false;           // True for 1-key initial prefix edge
};

struct RawOffsetLattice {
    std::size_t start_pos = 0;        // First non-apostrophe index in raw_input
    std::size_t raw_len = 0;          // raw_input.size()
    // edges_from[pos] holds all outgoing LatticeEdges starting at byte offset `pos`
    std::vector<std::vector<LatticeEdge>> edges_from;
    // Stripped initial sequence if raw_input can be queried as a 2..8 whole-word abbreviation
    std::string stripped_letters;
    std::uint64_t whole_word_abbrev_key = 0; // Non-zero if 2 <= stripped_letters.size() <= 8
};

class ShuangpinTable {
public:
    [[nodiscard]] static std::size_t syllable_count() noexcept;

    [[nodiscard]] static const SyllableInfo& syllable_info(SyllableId id) noexcept;

    // Normalizes full Pinyin (including ü/v, lue->lve, r->er, n->en, ng->eng) and looks up SyllableId.
    [[nodiscard]] static SyllableId find_syllable(std::string_view full_pinyin) noexcept;

    // Encodes a single full-Pinyin syllable into its 2-letter Xiaohe Shuangpin code.
    [[nodiscard]] static std::expected<std::array<char, 2>, std::string_view>
    encode_pinyin(std::string_view full_pinyin) noexcept;

    // Decodes a 2-letter Xiaohe Shuangpin pair (e.g. 'l','o' -> {luo, lo}; 'x','n' -> {xiao}).
    [[nodiscard]] static std::span<const SyllableId>
    decode_pair(char c1, char c2) noexcept;

    // Returns all canonical SyllableIds whose Xiaohe initial key equals `ini_key` ('a'..'z').
    [[nodiscard]] static std::span<const SyllableId>
    syllables_for_initial_key(char ini_key) noexcept;

    // Packs 2..8 lowercase 'a'..'z' initial letters (ignoring '\'') into MSB-sorted uint64_t key.
    // Returns 0 if letter count < 2 or > 8 or contains non-a..z characters (other than '\'').
    [[nodiscard]] static std::uint64_t
    pack_abbrev_key(std::string_view code_or_initials) noexcept;

    [[nodiscard]] static std::uint64_t
    pack_syllable_initials(std::span<const SyllableId> syllables) noexcept;

    // Builds the raw-byte-offset DAG lattice for `raw_code` (supporting '\'' separators).
    [[nodiscard]] static RawOffsetLattice
    build_lattice(std::string_view raw_code);

    // Formats remaining unconsumed shuangpin code with readable syllable separators (e.g. "xn'he'ul'pb").
    [[nodiscard]] static std::string
    format_preedit_code(std::string_view raw_code);
};

} // namespace flypy
