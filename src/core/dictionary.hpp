#pragma once

#include "core/shuangpin.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace flypy {

using WordId = std::uint32_t;
inline constexpr WordId kInvalidWordId = 0xFFFFFFFFu;
inline constexpr WordId kUserWordIdBit = 0x80000000u;

inline constexpr std::uint32_t kDictMagic = 0x50594C46u; // "FLYP" little-endian
inline constexpr std::uint32_t kDictVersion = 2u;

struct BinaryDictHeader {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t word_count;
    std::uint32_t vocab_count;
    std::uint32_t trie_node_count;
    std::uint32_t trie_edge_count;
    std::uint32_t trie_word_id_count;
    std::uint32_t abbrev_count;
    std::uint32_t bigram_edge_count;
    std::uint32_t payload_crc32;
    std::uint32_t words_offset;
    std::uint32_t trie_nodes_offset;
    std::uint32_t trie_edges_offset;
    std::uint32_t trie_words_offset;
    std::uint32_t abbrev_offset;
    std::uint32_t utf8_rev_offset;
    std::uint32_t bigram_rows_offset;
    std::uint32_t bigram_edges_offset;
    std::uint32_t syl_pool_offset;
    std::uint32_t utf8_pool_offset;
};
static_assert(sizeof(BinaryDictHeader) == 80, "BinaryDictHeader must be 80 bytes (16B aligned)");

struct BinaryWordRecord {
    std::uint32_t utf8_offset;
    std::uint32_t syl_offset;
    std::uint32_t vocab_id;
    std::int16_t log10_prob_centi;
    std::int16_t backoff_centi;
    std::uint16_t utf8_len;
    std::uint8_t syl_len;
    std::uint8_t flags;
};
static_assert(sizeof(BinaryWordRecord) == 20, "BinaryWordRecord must be 20 bytes");

struct BinaryTrieNode {
    std::uint32_t edge_begin;
    std::uint32_t edge_end;
    std::uint32_t word_begin;
    std::uint32_t word_end;
};
static_assert(sizeof(BinaryTrieNode) == 16, "BinaryTrieNode must be 16 bytes");

struct BinaryTrieEdge {
    std::uint16_t syllable_id;
    std::uint16_t reserved;
    std::uint32_t target_node;
};
static_assert(sizeof(BinaryTrieEdge) == 8, "BinaryTrieEdge must be 8 bytes");

struct BinaryAbbrevEntry {
    std::uint64_t packed_key;
    std::uint32_t word_id;
    std::int32_t score_centi;
};
static_assert(sizeof(BinaryAbbrevEntry) == 16, "BinaryAbbrevEntry must be 16 bytes");

struct WordView {
    WordId word_id = kInvalidWordId;
    std::uint32_t vocab_id = kInvalidWordId;
    std::string_view text;
    std::vector<SyllableId> syllables;
    float log10_prob = -10.0f;
    float backoff = 0.0f;
};

class SystemDictionary {
public:
    SystemDictionary() = default;
    ~SystemDictionary();

    SystemDictionary(const SystemDictionary&) = delete;
    SystemDictionary& operator=(const SystemDictionary&) = delete;
    SystemDictionary(SystemDictionary&& other) noexcept;
    SystemDictionary& operator=(SystemDictionary&& other) noexcept;

    // Zero-copy load from embedded .rodata span (verifies magic, bounds, and CRC32 if verify_crc=true)
    [[nodiscard]] std::expected<void, std::string>
    load_from_memory(std::span<const std::byte> bytes, bool verify_crc = true);

    // Zero-copy mmap load from external dictionary file
    [[nodiscard]] std::expected<void, std::string>
    load_from_file(const std::string& path, bool verify_crc = true);

    [[nodiscard]] bool is_loaded() const noexcept { return !data_.empty(); }
    [[nodiscard]] std::uint32_t word_count() const noexcept { return header_.word_count; }
    [[nodiscard]] std::uint32_t vocab_count() const noexcept { return header_.vocab_count; }

    // Direct WordRecord accessors (endian & alignment safe)
    [[nodiscard]] BinaryWordRecord word_record(WordId id) const noexcept;
    [[nodiscard]] std::string_view word_text(WordId id) const noexcept;
    [[nodiscard]] std::string_view word_text(const BinaryWordRecord& rec) const noexcept;
    [[nodiscard]] std::vector<SyllableId> word_syllables(WordId id) const;
    [[nodiscard]] float word_log10_prob(WordId id) const noexcept;
    [[nodiscard]] float word_backoff(WordId id) const noexcept;
    [[nodiscard]] std::uint32_t word_vocab_id(WordId id) const noexcept;

    // Flat Syllable Trie navigation (node 0 = root; returns UINT32_MAX if no edge)
    [[nodiscard]] std::uint32_t trie_root() const noexcept { return 0; }
    [[nodiscard]] std::uint32_t trie_step(std::uint32_t node_idx, SyllableId syl) const noexcept;
    [[nodiscard]] BinaryTrieNode trie_node(std::uint32_t node_idx) const noexcept;
    [[nodiscard]] WordId trie_word_at(std::uint32_t trie_word_idx) const noexcept;

    // Collects up to `limit` exact WordIds at `node_idx` (already sorted descending by prob)
    void collect_node_words(std::uint32_t node_idx, std::size_t limit, std::vector<WordId>& out) const;

    // Collects up to `limit` descendant prefix-completion WordIds strictly below `node_idx`
    void collect_subtree_completions(std::uint32_t node_idx, std::size_t max_depth,
                                     std::size_t limit, std::vector<WordId>& out) const;

    // Whole-word initial abbreviation lookup (2 <= K <= 8, e.g. "xhup" -> "小鹤双拼")
    void lookup_abbreviation(std::uint64_t packed_key, std::size_t limit, std::vector<WordId>& out) const;

    // Reverse lookup by exact UTF-8 word/character -> returns all matching WordIds (all readings)
    [[nodiscard]] std::vector<WordId> lookup_by_utf8(std::string_view utf8_word) const;

    // Signed bigram delta lookup: returns delta if (prev_vocab_id -> curr_vocab_id) exists,
    // else returns `prev_backoff` (KenLM backoff penalty of prev word).
    [[nodiscard]] float transition_delta(std::uint32_t prev_vocab_id, float prev_backoff,
                                         std::uint32_t curr_vocab_id) const noexcept;

private:
    void release_mmap() noexcept;

    std::span<const std::byte> data_{};
    void* mmap_addr_ = nullptr;
    std::size_t mmap_size_ = 0;
    BinaryDictHeader header_{};
};

// Dynamic user frequency & auto-phrase learning dictionary with debounced PID-safe atomic merge
struct UserDictEntry {
    std::string code;              // Normalized 2*K shuangpin code, e.g. "xnheulpb"
    std::string word;              // UTF-8 phrase, e.g. "小鹤双拼"
    std::uint64_t abbrev_key = 0;  // Initial abbreviation key for 2..8 char words
    std::uint32_t base_hits = 0;   // Last synced disk hit count
    std::int32_t pending_delta = 0;// Local unsaved delta hits (prevents multi-process double counting!)
    std::uint64_t last_seq = 0;    // Monotonic MRU sequence counter

    [[nodiscard]] std::uint32_t total_hits() const noexcept {
        const std::int64_t sum = static_cast<std::int64_t>(base_hits) + pending_delta;
        return sum > 0 ? static_cast<std::uint32_t>(sum) : 0u;
    }
};

class UserDictionary {
public:
    static constexpr std::size_t kMaxEntries = 20000;
    static constexpr std::size_t kMinAutoPhraseChars = 2;
    static constexpr std::size_t kMaxAutoPhraseChars = 4;

    UserDictionary() = default;

    [[nodiscard]] bool load(const std::string& path);

    // Flushes pending deltas/tombstones atomically to disk (merging external concurrent updates!)
    [[nodiscard]] bool flush();
    [[nodiscard]] bool flush_if_due(std::int64_t now_ms, std::int64_t debounce_ms = 3000);

    [[nodiscard]] bool is_dirty() const noexcept { return dirty_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

    // Records user explicitly selecting `(code, word)`.
    // If `is_auto_composed` is true, caps to 2..4 chars and starts at probationary hit_count = 1.
    void record_selection(std::string_view raw_shuangpin_code, std::string_view word,
                          bool is_auto_composed = false);

    // Deletes a user entry and records a tombstone so concurrent sync won't resurrect it.
    bool remove_entry(std::string_view raw_shuangpin_code, std::string_view word);
    bool remove_word_any_code(std::string_view word);

    // Returns bounded log10 score boost for `(code, word)`. Probationary (hits==1 auto) gets modest boost.
    [[nodiscard]] float compute_boost(const UserDictEntry& entry) const noexcept;

    [[nodiscard]] std::vector<const UserDictEntry*>
    lookup_exact(std::string_view normalized_code) const;

    [[nodiscard]] std::vector<const UserDictEntry*>
    lookup_prefix(std::string_view normalized_code_prefix, std::size_t limit = 8) const;

    [[nodiscard]] std::vector<const UserDictEntry*>
    lookup_abbreviation(std::uint64_t abbrev_key, std::size_t limit = 8) const;

    [[nodiscard]] static std::string normalize_code(std::string_view raw_code);

private:
    void rebuild_indices();
    void enforce_capacity();

    std::string path_;
    std::int64_t disk_mtime_sec_ = 0;
    std::int64_t disk_mtime_nsec_ = 0;
    std::int64_t disk_size_ = 0;

    bool dirty_ = false;
    std::int64_t last_dirty_ms_ = 0;
    std::uint64_t seq_counter_ = 1;

    // Primary storage keyed by "code\tword"
    std::unordered_map<std::string, UserDictEntry> entries_;
    std::unordered_set<std::string> pending_tombstones_;

    // Fast lookup indices
    std::unordered_map<std::string, std::vector<std::string>> by_code_;
    std::unordered_map<std::uint64_t, std::vector<std::string>> by_abbrev_;
};

} // namespace flypy
