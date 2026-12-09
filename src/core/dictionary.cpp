#include "core/dictionary.hpp"
#include "core/platform_nosudo.hpp"
#include "core/utf8.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace flypy {

SystemDictionary::~SystemDictionary() {
    release_mmap();
}

SystemDictionary::SystemDictionary(SystemDictionary&& other) noexcept
    : data_(other.data_),
      mmap_addr_(other.mmap_addr_),
      mmap_size_(other.mmap_size_),
      header_(other.header_) {
    other.data_ = {};
    other.mmap_addr_ = nullptr;
    other.mmap_size_ = 0;
    other.header_ = {};
}

SystemDictionary& SystemDictionary::operator=(SystemDictionary&& other) noexcept {
    if (this != &other) {
        release_mmap();
        data_ = other.data_;
        mmap_addr_ = other.mmap_addr_;
        mmap_size_ = other.mmap_size_;
        header_ = other.header_;
        other.data_ = {};
        other.mmap_addr_ = nullptr;
        other.mmap_size_ = 0;
        other.header_ = {};
    }
    return *this;
}

void SystemDictionary::release_mmap() noexcept {
    if (mmap_addr_ != nullptr && mmap_size_ > 0) {
        ::munmap(mmap_addr_, mmap_size_);
    }
    mmap_addr_ = nullptr;
    mmap_size_ = 0;
    data_ = {};
    header_ = {};
}

std::expected<void, std::string>
SystemDictionary::load_from_memory(std::span<const std::byte> bytes, bool verify_crc) {
    release_mmap();
    if (bytes.size() < sizeof(BinaryDictHeader)) {
        return std::unexpected("Dictionary image smaller than 80-byte header");
    }

    BinaryDictHeader hdr{};
    const auto* p = bytes.data();
    hdr.magic = read_le<std::uint32_t>(p + 0);
    hdr.version = read_le<std::uint32_t>(p + 4);
    hdr.word_count = read_le<std::uint32_t>(p + 8);
    hdr.vocab_count = read_le<std::uint32_t>(p + 12);
    hdr.trie_node_count = read_le<std::uint32_t>(p + 16);
    hdr.trie_edge_count = read_le<std::uint32_t>(p + 20);
    hdr.trie_word_id_count = read_le<std::uint32_t>(p + 24);
    hdr.abbrev_count = read_le<std::uint32_t>(p + 28);
    hdr.bigram_edge_count = read_le<std::uint32_t>(p + 32);
    hdr.payload_crc32 = read_le<std::uint32_t>(p + 36);
    hdr.words_offset = read_le<std::uint32_t>(p + 40);
    hdr.trie_nodes_offset = read_le<std::uint32_t>(p + 44);
    hdr.trie_edges_offset = read_le<std::uint32_t>(p + 48);
    hdr.trie_words_offset = read_le<std::uint32_t>(p + 52);
    hdr.abbrev_offset = read_le<std::uint32_t>(p + 56);
    hdr.utf8_rev_offset = read_le<std::uint32_t>(p + 60);
    hdr.bigram_rows_offset = read_le<std::uint32_t>(p + 64);
    hdr.bigram_edges_offset = read_le<std::uint32_t>(p + 68);
    hdr.syl_pool_offset = read_le<std::uint32_t>(p + 72);
    hdr.utf8_pool_offset = read_le<std::uint32_t>(p + 76);

    if (hdr.magic != kDictMagic) {
        return std::unexpected("Invalid dictionary magic (expected FLYP)");
    }
    if (hdr.version != kDictVersion) {
        return std::unexpected("Unsupported dictionary version");
    }
    if (hdr.trie_node_count == 0) {
        return std::unexpected("Dictionary has empty Trie");
    }

    auto check_range = [&](std::uint64_t off, std::uint64_t count, std::uint64_t elem_sz) -> bool {
        if (off < sizeof(BinaryDictHeader)) return false;
        const std::uint64_t end = off + count * elem_sz;
        return end >= off && end <= bytes.size();
    };

    if (!check_range(hdr.words_offset, hdr.word_count, sizeof(BinaryWordRecord)) ||
        !check_range(hdr.trie_nodes_offset, hdr.trie_node_count, sizeof(BinaryTrieNode)) ||
        !check_range(hdr.trie_edges_offset, hdr.trie_edge_count, sizeof(BinaryTrieEdge)) ||
        !check_range(hdr.trie_words_offset, hdr.trie_word_id_count, sizeof(std::uint32_t)) ||
        !check_range(hdr.abbrev_offset, hdr.abbrev_count, sizeof(BinaryAbbrevEntry)) ||
        !check_range(hdr.utf8_rev_offset, hdr.word_count, sizeof(std::uint32_t)) ||
        !check_range(hdr.bigram_rows_offset, static_cast<std::uint64_t>(hdr.vocab_count) + 1, sizeof(std::uint32_t)) ||
        !check_range(hdr.bigram_edges_offset, hdr.bigram_edge_count, sizeof(std::uint32_t)) ||
        hdr.syl_pool_offset > bytes.size() ||
        hdr.utf8_pool_offset > bytes.size()) {
        return std::unexpected("Corrupt dictionary section offsets");
    }

    if (verify_crc) {
        const auto payload = bytes.subspan(sizeof(BinaryDictHeader));
        const std::uint32_t actual_crc = compute_crc32(payload);
        if (actual_crc != hdr.payload_crc32) {
            return std::unexpected("Dictionary CRC32 checksum mismatch");
        }
    }

    const std::size_t syl_cnt = ShuangpinTable::syllable_count();

    // Validate internal record, Trie, index, and CSR offsets against OOB reads
    for (std::uint32_t i = 0; i < hdr.word_count; ++i) {
        const auto* base = p + hdr.words_offset + static_cast<std::size_t>(i) * sizeof(BinaryWordRecord);
        const auto u_off = read_le<std::uint32_t>(base + 0);
        const auto s_off = read_le<std::uint32_t>(base + 4);
        const auto vid = read_le<std::uint32_t>(base + 8);
        const auto u_len = read_le<std::uint16_t>(base + 16);
        const auto s_len = static_cast<std::uint8_t>(base[18]);

        if (static_cast<std::uint64_t>(hdr.utf8_pool_offset) + u_off + u_len > bytes.size()) {
            return std::unexpected("Corrupt dictionary word UTF-8 offset");
        }
        const std::uint64_t syl_byte_off =
            static_cast<std::uint64_t>(hdr.syl_pool_offset) +
            static_cast<std::uint64_t>(s_off) * sizeof(std::uint16_t);
        if (syl_byte_off + static_cast<std::uint64_t>(s_len) * sizeof(std::uint16_t) > bytes.size()) {
            return std::unexpected("Corrupt dictionary word syllable offset");
        }
        if (hdr.vocab_count == 0 ? (vid != 0) : (vid >= hdr.vocab_count)) {
            return std::unexpected("Corrupt dictionary word vocab_id");
        }
        for (std::uint8_t k = 0; k < s_len; ++k) {
            const auto sid = read_le<std::uint16_t>(p + syl_byte_off + k * sizeof(std::uint16_t));
            if (sid >= syl_cnt) {
                return std::unexpected("Corrupt dictionary syllable ID");
            }
        }
    }

    for (std::uint32_t i = 0; i < hdr.trie_node_count; ++i) {
        const auto* nbase = p + hdr.trie_nodes_offset + static_cast<std::size_t>(i) * sizeof(BinaryTrieNode);
        const auto eb = read_le<std::uint32_t>(nbase + 0);
        const auto ee = read_le<std::uint32_t>(nbase + 4);
        const auto wb = read_le<std::uint32_t>(nbase + 8);
        const auto we = read_le<std::uint32_t>(nbase + 12);
        if (eb > ee || ee > hdr.trie_edge_count || wb > we || we > hdr.trie_word_id_count) {
            return std::unexpected("Corrupt dictionary Trie node range");
        }
    }

    for (std::uint32_t i = 0; i < hdr.trie_edge_count; ++i) {
        const auto* ebase = p + hdr.trie_edges_offset + static_cast<std::size_t>(i) * sizeof(BinaryTrieEdge);
        const auto esyl = read_le<std::uint16_t>(ebase + 0);
        const auto target = read_le<std::uint32_t>(ebase + 4);
        if (esyl >= syl_cnt || target >= hdr.trie_node_count) {
            return std::unexpected("Corrupt dictionary Trie edge target");
        }
    }

    for (std::uint32_t i = 0; i < hdr.trie_word_id_count; ++i) {
        const auto wid = read_le<std::uint32_t>(p + hdr.trie_words_offset + static_cast<std::size_t>(i) * 4u);
        if (wid >= hdr.word_count) {
            return std::unexpected("Corrupt dictionary Trie word ID");
        }
    }

    for (std::uint32_t i = 0; i < hdr.abbrev_count; ++i) {
        const auto* abase = p + hdr.abbrev_offset + static_cast<std::size_t>(i) * sizeof(BinaryAbbrevEntry);
        const auto wid = read_le<std::uint32_t>(abase + 8);
        if (wid >= hdr.word_count) {
            return std::unexpected("Corrupt dictionary abbreviation word ID");
        }
    }

    for (std::uint32_t i = 0; i < hdr.word_count; ++i) {
        const auto wid = read_le<std::uint32_t>(p + hdr.utf8_rev_offset + static_cast<std::size_t>(i) * 4u);
        if (wid >= hdr.word_count) {
            return std::unexpected("Corrupt dictionary UTF-8 index word ID");
        }
    }

    std::uint32_t prev_bi_row = 0;
    for (std::uint32_t v = 0; v <= hdr.vocab_count; ++v) {
        const auto cur_bi_row = read_le<std::uint32_t>(p + hdr.bigram_rows_offset + static_cast<std::size_t>(v) * 4u);
        if (cur_bi_row < prev_bi_row || cur_bi_row > hdr.bigram_edge_count) {
            return std::unexpected("Corrupt dictionary CSR bigram row offset");
        }
        prev_bi_row = cur_bi_row;
    }

    data_ = bytes;
    header_ = hdr;
    return {};
}

std::expected<void, std::string>
SystemDictionary::load_from_file(const std::string& path, bool verify_crc) {
    release_mmap();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected("Failed to open dictionary file: " + path);
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(BinaryDictHeader))) {
        ::close(fd);
        return std::unexpected("Invalid dictionary file size: " + path);
    }
    const auto sz = static_cast<std::size_t>(st.st_size);
    void* addr = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (addr == MAP_FAILED) {
        return std::unexpected("mmap failed for dictionary file: " + path);
    }
    auto res = load_from_memory(std::span<const std::byte>(static_cast<const std::byte*>(addr), sz), verify_crc);
    if (!res) {
        ::munmap(addr, sz);
        return res;
    }
    mmap_addr_ = addr;
    mmap_size_ = sz;
    return {};
}

BinaryWordRecord SystemDictionary::word_record(WordId id) const noexcept {
    BinaryWordRecord rec{};
    if (id >= header_.word_count) return rec;
    const auto* base = data_.data() + header_.words_offset + static_cast<std::size_t>(id) * sizeof(BinaryWordRecord);
    rec.utf8_offset = read_le<std::uint32_t>(base + 0);
    rec.syl_offset = read_le<std::uint32_t>(base + 4);
    rec.vocab_id = read_le<std::uint32_t>(base + 8);
    rec.log10_prob_centi = read_le<std::int16_t>(base + 12);
    rec.backoff_centi = read_le<std::int16_t>(base + 14);
    rec.utf8_len = read_le<std::uint16_t>(base + 16);
    rec.syl_len = static_cast<std::uint8_t>(base[18]);
    rec.flags = static_cast<std::uint8_t>(base[19]);
    return rec;
}

std::string_view SystemDictionary::word_text(const BinaryWordRecord& rec) const noexcept {
    const std::uint64_t off = static_cast<std::uint64_t>(header_.utf8_pool_offset) + rec.utf8_offset;
    if (off + rec.utf8_len > data_.size()) return {};
    return std::string_view(reinterpret_cast<const char*>(data_.data() + static_cast<std::size_t>(off)), rec.utf8_len);
}

std::string_view SystemDictionary::word_text(WordId id) const noexcept {
    if (id >= header_.word_count) return {};
    return word_text(word_record(id));
}

std::vector<SyllableId> SystemDictionary::word_syllables(WordId id) const {
    std::vector<SyllableId> out;
    if (id >= header_.word_count) return out;
    const auto rec = word_record(id);
    const std::uint64_t byte_off = static_cast<std::uint64_t>(header_.syl_pool_offset) +
                                   static_cast<std::uint64_t>(rec.syl_offset) * sizeof(std::uint16_t);
    if (byte_off + static_cast<std::uint64_t>(rec.syl_len) * sizeof(std::uint16_t) > data_.size()) {
        return out;
    }
    const std::size_t syl_cnt = ShuangpinTable::syllable_count();
    out.reserve(rec.syl_len);
    for (std::uint8_t i = 0; i < rec.syl_len; ++i) {
        const auto sid = read_le<std::uint16_t>(
            data_.data() + static_cast<std::size_t>(byte_off) + i * sizeof(std::uint16_t));
        if (sid >= syl_cnt) {
            out.clear();
            return out;
        }
        out.push_back(sid);
    }
    return out;
}

float SystemDictionary::word_log10_prob(WordId id) const noexcept {
    if (id >= header_.word_count) return -20.0f;
    return static_cast<float>(word_record(id).log10_prob_centi) * 0.01f;
}

float SystemDictionary::word_backoff(WordId id) const noexcept {
    if (id >= header_.word_count) return 0.0f;
    return static_cast<float>(word_record(id).backoff_centi) * 0.01f;
}

std::uint32_t SystemDictionary::word_vocab_id(WordId id) const noexcept {
    if (id >= header_.word_count) return kInvalidWordId;
    return word_record(id).vocab_id;
}

BinaryTrieNode SystemDictionary::trie_node(std::uint32_t node_idx) const noexcept {
    BinaryTrieNode node{};
    if (node_idx >= header_.trie_node_count) return node;
    const auto* base = data_.data() + header_.trie_nodes_offset +
                       static_cast<std::size_t>(node_idx) * sizeof(BinaryTrieNode);
    node.edge_begin = read_le<std::uint32_t>(base + 0);
    node.edge_end = read_le<std::uint32_t>(base + 4);
    node.word_begin = read_le<std::uint32_t>(base + 8);
    node.word_end = read_le<std::uint32_t>(base + 12);
    return node;
}

WordId SystemDictionary::trie_word_at(std::uint32_t trie_word_idx) const noexcept {
    if (trie_word_idx >= header_.trie_word_id_count) return kInvalidWordId;
    return read_le<std::uint32_t>(
        data_.data() + header_.trie_words_offset + static_cast<std::size_t>(trie_word_idx) * sizeof(std::uint32_t));
}

std::uint32_t SystemDictionary::trie_step(std::uint32_t node_idx, SyllableId syl) const noexcept {
    if (node_idx >= header_.trie_node_count) return kInvalidWordId;
    const auto node = trie_node(node_idx);
    if (node.edge_begin > node.edge_end || node.edge_end > header_.trie_edge_count) {
        return kInvalidWordId;
    }
    std::uint32_t lo = node.edge_begin;
    std::uint32_t hi = node.edge_end;
    while (lo < hi) {
        const std::uint32_t mid = lo + ((hi - lo) >> 1);
        const auto* ebase = data_.data() + header_.trie_edges_offset +
                            static_cast<std::size_t>(mid) * sizeof(BinaryTrieEdge);
        const auto esyl = read_le<std::uint16_t>(ebase + 0);
        if (esyl < syl) {
            lo = mid + 1;
        } else if (esyl > syl) {
            hi = mid;
        } else {
            const auto target = read_le<std::uint32_t>(ebase + 4);
            return (target < header_.trie_node_count) ? target : kInvalidWordId;
        }
    }
    return kInvalidWordId;
}

void SystemDictionary::collect_node_words(std::uint32_t node_idx, std::size_t limit,
                                          std::vector<WordId>& out) const {
    if (node_idx >= header_.trie_node_count || limit == 0) return;
    const auto node = trie_node(node_idx);
    if (node.word_begin > node.word_end || node.word_end > header_.trie_word_id_count) return;
    const std::uint32_t avail = node.word_end - node.word_begin;
    const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::size_t>(avail, limit));
    for (std::uint32_t i = 0; i < take; ++i) {
        const WordId wid = trie_word_at(node.word_begin + i);
        if (wid < header_.word_count) {
            out.push_back(wid);
        }
    }
}

void SystemDictionary::collect_subtree_completions(std::uint32_t node_idx, std::size_t max_depth,
                                                   std::size_t limit, std::vector<WordId>& out) const {
    if (node_idx >= header_.trie_node_count || max_depth == 0 || limit == 0) return;

    struct CandidateScore {
        WordId wid;
        std::int16_t score;
    };
    std::vector<CandidateScore> found;
    found.reserve(limit * 4);

    // Bounded BFS over Trie descendants (capped at 96 visited nodes for guaranteed < 5us latency)
    struct QueueItem {
        std::uint32_t node;
        std::uint8_t depth;
    };
    std::vector<QueueItem> queue;
    queue.reserve(96);
    queue.push_back({node_idx, 0});

    std::size_t head = 0;
    while (head < queue.size() && queue.size() < 96) {
        const auto cur = queue[head++];
        if (cur.node >= header_.trie_node_count) continue;
        const auto tnode = trie_node(cur.node);
        if (cur.depth > 0 && tnode.word_begin <= tnode.word_end && tnode.word_end <= header_.trie_word_id_count) {
            // Take top 3 words from each visited descendant node
            const std::uint32_t cnt = std::min<std::uint32_t>(tnode.word_end - tnode.word_begin, 3u);
            for (std::uint32_t i = 0; i < cnt; ++i) {
                const WordId wid = trie_word_at(tnode.word_begin + i);
                if (wid < header_.word_count) {
                    found.push_back({wid, word_record(wid).log10_prob_centi});
                }
            }
        }
        if (cur.depth < max_depth && tnode.edge_begin <= tnode.edge_end && tnode.edge_end <= header_.trie_edge_count) {
            for (std::uint32_t e = tnode.edge_begin; e < tnode.edge_end && queue.size() < 96; ++e) {
                const auto* ebase = data_.data() + header_.trie_edges_offset +
                                    static_cast<std::size_t>(e) * sizeof(BinaryTrieEdge);
                const std::uint32_t child = read_le<std::uint32_t>(ebase + 4);
                if (child < header_.trie_node_count) {
                    queue.push_back({child, static_cast<std::uint8_t>(cur.depth + 1)});
                }
            }
        }
    }

    std::sort(found.begin(), found.end(), [](const CandidateScore& a, const CandidateScore& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.wid < b.wid;
    });

    const std::size_t take = std::min(found.size(), limit);
    for (std::size_t i = 0; i < take; ++i) {
        out.push_back(found[i].wid);
    }
}

void SystemDictionary::lookup_abbreviation(std::uint64_t packed_key, std::size_t limit,
                                           std::vector<WordId>& out) const {
    if (packed_key == 0 || header_.abbrev_count == 0 || limit == 0) return;

    std::uint32_t lo = 0;
    std::uint32_t hi = header_.abbrev_count;
    while (lo < hi) {
        const std::uint32_t mid = lo + ((hi - lo) >> 1);
        const auto* base = data_.data() + header_.abbrev_offset +
                           static_cast<std::size_t>(mid) * sizeof(BinaryAbbrevEntry);
        const auto k = read_le<std::uint64_t>(base);
        if (k < packed_key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    std::size_t count = 0;
    for (std::uint32_t idx = lo; idx < header_.abbrev_count && count < limit; ++idx) {
        const auto* base = data_.data() + header_.abbrev_offset +
                           static_cast<std::size_t>(idx) * sizeof(BinaryAbbrevEntry);
        if (read_le<std::uint64_t>(base) != packed_key) break;
        const WordId wid = read_le<std::uint32_t>(base + 8);
        if (wid < header_.word_count) {
            out.push_back(wid);
            ++count;
        }
    }
}

std::vector<WordId> SystemDictionary::lookup_by_utf8(std::string_view utf8_word) const {
    std::vector<WordId> out;
    if (utf8_word.empty() || header_.word_count == 0) return out;

    std::uint32_t lo = 0;
    std::uint32_t hi = header_.word_count;
    while (lo < hi) {
        const std::uint32_t mid = lo + ((hi - lo) >> 1);
        const WordId wid = read_le<std::uint32_t>(
            data_.data() + header_.utf8_rev_offset + static_cast<std::size_t>(mid) * sizeof(std::uint32_t));
        if (word_text(wid) < utf8_word) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    for (std::uint32_t idx = lo; idx < header_.word_count; ++idx) {
        const WordId wid = read_le<std::uint32_t>(
            data_.data() + header_.utf8_rev_offset + static_cast<std::size_t>(idx) * sizeof(std::uint32_t));
        if (word_text(wid) != utf8_word) break;
        if (wid < header_.word_count) {
            out.push_back(wid);
        }
    }
    // Order multiple readings of a heteronym descending by log10 probability
    std::sort(out.begin(), out.end(), [&](WordId a, WordId b) {
        return word_record(a).log10_prob_centi > word_record(b).log10_prob_centi;
    });
    return out;
}

float SystemDictionary::transition_delta(std::uint32_t prev_vocab_id, float prev_backoff,
                                         std::uint32_t curr_vocab_id) const noexcept {
    if (prev_vocab_id >= header_.vocab_count || curr_vocab_id >= header_.vocab_count) {
        return 0.0f;
    }
    const auto* rows_base = data_.data() + header_.bigram_rows_offset;
    const std::uint32_t beg = read_le<std::uint32_t>(rows_base + static_cast<std::size_t>(prev_vocab_id) * 4);
    const std::uint32_t end = read_le<std::uint32_t>(rows_base + static_cast<std::size_t>(prev_vocab_id + 1) * 4);
    if (beg > end || end > header_.bigram_edge_count) {
        return prev_backoff;
    }

    std::uint32_t lo = beg;
    std::uint32_t hi = end;
    const auto* edges_base = data_.data() + header_.bigram_edges_offset;
    while (lo < hi) {
        const std::uint32_t mid = lo + ((hi - lo) >> 1);
        const std::uint32_t packed = read_le<std::uint32_t>(edges_base + static_cast<std::size_t>(mid) * 4);
        const std::uint32_t target_vocab = packed & 0xFFFFFu;
        if (target_vocab < curr_vocab_id) {
            lo = mid + 1;
        } else if (target_vocab > curr_vocab_id) {
            hi = mid;
        } else {
            // Guaranteed two's-complement arithmetic right shift in C++20/23
            const std::int32_t delta_centi = static_cast<std::int32_t>(packed) >> 20;
            return static_cast<float>(delta_centi) * 0.01f;
        }
    }
    return prev_backoff;
}

// ============================================================================
// UserDictionary implementation
// ============================================================================

std::string UserDictionary::normalize_code(std::string_view raw_code) {
    std::string out;
    out.reserve(raw_code.size());
    for (char c : raw_code) {
        if (c == '\'') continue;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c >= 'a' && c <= 'z') out.push_back(c);
    }
    return out;
}

namespace {

[[nodiscard]] bool is_valid_full_shuangpin_code(std::string_view norm_code, std::size_t cp_len) noexcept {
    if (cp_len == 0 || norm_code.size() != cp_len * 2) return false;
    for (std::size_t i = 0; i < norm_code.size(); i += 2) {
        if (ShuangpinTable::decode_pair(norm_code[i], norm_code[i + 1]).empty()) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::uint64_t compute_code_abbrev(std::string_view norm_code, std::size_t cp_len) noexcept {
    // Only index 2..8 syllable full 2*K Shuangpin codes into the abbreviation table
    if (cp_len < 2 || cp_len > kMaxAbbrevLen || !is_valid_full_shuangpin_code(norm_code, cp_len)) {
        return 0;
    }
    std::string initials;
    initials.reserve(cp_len);
    for (std::size_t i = 0; i < norm_code.size(); i += 2) {
        initials.push_back(norm_code[i]);
    }
    return ShuangpinTable::pack_abbrev_key(initials);
}

[[nodiscard]] std::string make_user_key(std::string_view code, std::string_view word) {
    std::string k;
    k.reserve(code.size() + 1 + word.size());
    k.append(code);
    k.push_back('\t');
    k.append(word);
    return k;
}

struct ParsedTsvRow {
    std::string code;
    std::string word;
    std::uint32_t hits = 0;
    std::uint64_t seq = 0;
};

[[nodiscard]] std::vector<ParsedTsvRow> read_user_tsv_file(const std::string& path) {
    std::vector<ParsedTsvRow> rows;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return rows;
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const auto t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        const auto t3 = line.find('\t', t2 + 1);

        ParsedTsvRow r;
        r.code = UserDictionary::normalize_code(std::string_view(line).substr(0, t1));
        r.word = line.substr(t1 + 1, t2 - (t1 + 1));
        if (r.code.empty() || r.word.empty() || !utf8::is_valid(r.word)) continue;
        const std::size_t cp_len = utf8::codepoint_count(r.word);
        if (cp_len > 12 || !is_valid_full_shuangpin_code(r.code, cp_len)) continue;

        const std::string hits_s = (t3 == std::string::npos)
                                       ? line.substr(t2 + 1)
                                       : line.substr(t2 + 1, t3 - (t2 + 1));
        r.hits = static_cast<std::uint32_t>(std::strtoul(hits_s.c_str(), nullptr, 10));
        if (t3 != std::string::npos) {
            const std::string seq_s = line.substr(t3 + 1);
            r.seq = static_cast<std::uint64_t>(std::strtoull(seq_s.c_str(), nullptr, 10));
        }
        if (r.hits > 0) {
            rows.push_back(std::move(r));
        }
    }
    return rows;
}

} // namespace

bool UserDictionary::load(const std::string& path) {
    path_ = path;
    entries_.clear();
    pending_tombstones_.clear();
    by_code_.clear();
    by_abbrev_.clear();
    dirty_ = false;
    seq_counter_ = 1;

    struct stat st{};
    if (::stat(path_.c_str(), &st) != 0) {
        disk_mtime_sec_ = 0;
        disk_mtime_nsec_ = 0;
        disk_size_ = 0;
        return true; // Non-existent file on fresh user account is valid empty dictionary
    }
    disk_mtime_sec_ = st.st_mtim.tv_sec;
    disk_mtime_nsec_ = st.st_mtim.tv_nsec;
    disk_size_ = st.st_size;

    for (auto& r : read_user_tsv_file(path_)) {
        const std::string key = make_user_key(r.code, r.word);
        UserDictEntry e;
        e.code = std::move(r.code);
        e.word = std::move(r.word);
        e.abbrev_key = compute_code_abbrev(e.code, utf8::codepoint_count(e.word));
        e.base_hits = r.hits;
        e.pending_delta = 0;
        e.last_seq = r.seq;
        if (e.last_seq >= seq_counter_) {
            seq_counter_ = e.last_seq + 1;
        }
        entries_[key] = std::move(e);
    }

    enforce_capacity();
    rebuild_indices();
    return true;
}

void UserDictionary::record_selection(std::string_view raw_shuangpin_code, std::string_view word,
                                      bool is_auto_composed) {
    const std::string code = normalize_code(raw_shuangpin_code);
    if (code.empty() || word.empty()) return;

    const std::size_t cp_len = utf8::codepoint_count(word);
    if (is_auto_composed && (cp_len < kMinAutoPhraseChars || cp_len > kMaxAutoPhraseChars)) {
        return;
    }
    if (cp_len > 12 || !is_valid_full_shuangpin_code(code, cp_len)) return;

    const std::string key = make_user_key(code, word);
    pending_tombstones_.erase(key);

    auto it = entries_.find(key);
    if (it == entries_.end()) {
        UserDictEntry e;
        e.code = code;
        e.word = std::string(word);
        e.abbrev_key = compute_code_abbrev(e.code, cp_len);
        e.base_hits = 0;
        // Probationary hit_count = 1 for auto-composed phrase; explicit single selection starts at 2
        e.pending_delta = is_auto_composed ? 1 : 2;
        e.last_seq = seq_counter_++;
        entries_.emplace(key, std::move(e));
        enforce_capacity();
        rebuild_indices();
    } else {
        it->second.pending_delta += 1;
        it->second.last_seq = seq_counter_++;
        // Re-sort code bucket by hits/MRU
        rebuild_indices();
    }

    dirty_ = true;
    last_dirty_ms_ = monotonic_ms();
}

bool UserDictionary::remove_entry(std::string_view raw_shuangpin_code, std::string_view word) {
    const std::string code = normalize_code(raw_shuangpin_code);
    const std::string key = make_user_key(code, word);
    auto it = entries_.find(key);
    if (it == entries_.end()) return false;
    entries_.erase(it);
    pending_tombstones_.insert(key);
    rebuild_indices();
    dirty_ = true;
    last_dirty_ms_ = monotonic_ms();
    return true;
}

bool UserDictionary::remove_word_any_code(std::string_view word) {
    bool removed = false;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second.word == word) {
            pending_tombstones_.insert(it->first);
            it = entries_.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed) {
        rebuild_indices();
        dirty_ = true;
        last_dirty_ms_ = monotonic_ms();
    }
    return removed;
}

float UserDictionary::compute_boost(const UserDictEntry& entry) const noexcept {
    const std::uint32_t hits = entry.total_hits();
    if (hits == 0) return 0.0f;
    if (hits == 1) {
        // Probationary auto-learned phrase: gentle boost (+0.45 log10) so typos never hijack top-1 common words
        return 0.45f;
    }
    // Confirmed user phrase / selected word: bounded logarithmic boost + MRU recency bonus
    const float freq_boost = 1.45f + 0.65f * std::log10(static_cast<float>(hits));
    const std::uint64_t age = (seq_counter_ > entry.last_seq) ? (seq_counter_ - entry.last_seq) : 1;
    const float mru_bonus = (age <= 8) ? 0.55f : ((age <= 64) ? 0.25f : 0.05f);
    return std::min(4.20f, freq_boost + mru_bonus);
}

void UserDictionary::enforce_capacity() {
    if (entries_.size() <= kMaxEntries) return;

    std::vector<std::pair<std::string, std::uint64_t>> victims;
    victims.reserve(entries_.size());
    for (const auto& [k, e] : entries_) {
        // Evict probationary hits==1 items first, then oldest seq
        const std::uint64_t prio = (e.total_hits() <= 1 ? 0ULL : (1ULL << 56)) | (e.last_seq & 0x00FFFFFFFFFFFFFFULL);
        victims.emplace_back(k, prio);
    }
    std::sort(victims.begin(), victims.end(), [](const auto& a, const auto& b) {
        return a.second < b.second;
    });
    const std::size_t to_drop = entries_.size() - kMaxEntries;
    for (std::size_t i = 0; i < to_drop; ++i) {
        entries_.erase(victims[i].first);
    }
}

void UserDictionary::rebuild_indices() {
    by_code_.clear();
    by_abbrev_.clear();

    for (const auto& [k, e] : entries_) {
        if (e.total_hits() == 0) continue;
        by_code_[e.code].push_back(k);
        if (e.abbrev_key != 0) {
            by_abbrev_[e.abbrev_key].push_back(k);
        }
    }

    auto cmp = [&](const std::string& ka, const std::string& kb) {
        const auto& a = entries_.at(ka);
        const auto& b = entries_.at(kb);
        const auto ha = a.total_hits();
        const auto hb = b.total_hits();
        if ((ha > 1) != (hb > 1)) return (ha > 1);
        if (a.last_seq != b.last_seq) return a.last_seq > b.last_seq;
        return ha > hb;
    };

    for (auto& [_code, vec] : by_code_) {
        std::sort(vec.begin(), vec.end(), cmp);
    }
    for (auto& [_ab, vec] : by_abbrev_) {
        std::sort(vec.begin(), vec.end(), cmp);
    }
}

std::vector<const UserDictEntry*>
UserDictionary::lookup_exact(std::string_view normalized_code) const {
    std::vector<const UserDictEntry*> out;
    auto it = by_code_.find(std::string(normalized_code));
    if (it == by_code_.end()) return out;
    out.reserve(it->second.size());
    for (const auto& k : it->second) {
        auto eit = entries_.find(k);
        if (eit != entries_.end()) out.push_back(&eit->second);
    }
    return out;
}

std::vector<const UserDictEntry*>
UserDictionary::lookup_prefix(std::string_view normalized_code_prefix, std::size_t limit) const {
    std::vector<const UserDictEntry*> out;
    if (normalized_code_prefix.empty() || limit == 0) return out;
    for (const auto& [code, keys] : by_code_) {
        if (code.size() > normalized_code_prefix.size() && code.starts_with(normalized_code_prefix)) {
            for (const auto& k : keys) {
                auto eit = entries_.find(k);
                if (eit != entries_.end()) {
                    out.push_back(&eit->second);
                }
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const UserDictEntry* a, const UserDictEntry* b) {
        if (a->total_hits() != b->total_hits()) return a->total_hits() > b->total_hits();
        return a->last_seq > b->last_seq;
    });
    if (out.size() > limit) out.resize(limit);
    return out;
}

std::vector<const UserDictEntry*>
UserDictionary::lookup_abbreviation(std::uint64_t abbrev_key, std::size_t limit) const {
    std::vector<const UserDictEntry*> out;
    if (abbrev_key == 0 || limit == 0) return out;
    auto it = by_abbrev_.find(abbrev_key);
    if (it == by_abbrev_.end()) return out;
    for (const auto& k : it->second) {
        if (out.size() >= limit) break;
        auto eit = entries_.find(k);
        if (eit != entries_.end()) out.push_back(&eit->second);
    }
    return out;
}

bool UserDictionary::flush_if_due(std::int64_t now_ms, std::int64_t debounce_ms) {
    if (!dirty_ || path_.empty()) return true;
    if (now_ms - last_dirty_ms_ < debounce_ms) return true;
    return flush();
}

bool UserDictionary::flush() {
    if (!dirty_ || path_.empty()) return true;

    // Ensure parent directory exists
    if (auto slash = path_.rfind('/'); slash != std::string::npos && slash > 0) {
        (void)ensure_dir_recursive(std::string_view(path_).substr(0, slash));
    }

    // Check if another concurrent flypy process updated disk since our last load/flush
    struct stat st{};
    if (::stat(path_.c_str(), &st) == 0) {
        if (st.st_mtim.tv_sec != disk_mtime_sec_ ||
            st.st_mtim.tv_nsec != disk_mtime_nsec_ ||
            st.st_size != disk_size_) {
            // Merge disk base_hits + our local pending_delta linearly (zero double counting!)
            std::unordered_set<std::string> seen_on_disk;
            for (auto& r : read_user_tsv_file(path_)) {
                const std::string key = make_user_key(r.code, r.word);
                seen_on_disk.insert(key);
                if (pending_tombstones_.contains(key)) {
                    continue;
                }
                auto it = entries_.find(key);
                if (it == entries_.end()) {
                    UserDictEntry e;
                    e.code = std::move(r.code);
                    e.word = std::move(r.word);
                    e.abbrev_key = compute_code_abbrev(e.code, utf8::codepoint_count(e.word));
                    e.base_hits = r.hits;
                    e.pending_delta = 0;
                    e.last_seq = r.seq;
                    if (e.last_seq >= seq_counter_) seq_counter_ = e.last_seq + 1;
                    entries_.emplace(key, std::move(e));
                } else {
                    it->second.base_hits = r.hits;
                    if (r.seq > it->second.last_seq) {
                        it->second.last_seq = r.seq;
                    }
                    if (it->second.last_seq >= seq_counter_) {
                        seq_counter_ = it->second.last_seq + 1;
                    }
                }
            }
            // Any entry deleted on disk by another process loses its stale disk base_hits
            // so flushing local updates never resurrects cross-process deletions.
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (!seen_on_disk.contains(it->first)) {
                    it->second.base_hits = 0;
                    if (it->second.total_hits() == 0) {
                        it = entries_.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        }
    }

    enforce_capacity();

    // Sort deterministically before writing PID-scoped temp file
    std::vector<UserDictEntry*> sorted_rows;
    sorted_rows.reserve(entries_.size());
    for (auto& [_k, e] : entries_) {
        if (e.total_hits() > 0) {
            sorted_rows.push_back(&e);
        }
    }
    std::sort(sorted_rows.begin(), sorted_rows.end(), [](const UserDictEntry* a, const UserDictEntry* b) {
        if (a->code != b->code) return a->code < b->code;
        if (a->total_hits() != b->total_hits()) return a->total_hits() > b->total_hits();
        return a->word < b->word;
    });

    const std::string tmp_path = path_ + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    {
        std::ofstream ofs(tmp_path, std::ios::out | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << "# Flypy User Dictionary (code\\tword\\thits\\tseq)\n";
        for (const UserDictEntry* e : sorted_rows) {
            ofs << e->code << '\t' << e->word << '\t' << e->total_hits() << '\t' << e->last_seq << '\n';
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            ::unlink(tmp_path.c_str());
            return false;
        }
    }

    if (::rename(tmp_path.c_str(), path_.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        return false;
    }

    // Commit local pending deltas into base_hits now that disk reflects them
    for (auto& [_k, e] : entries_) {
        e.base_hits = e.total_hits();
        e.pending_delta = 0;
    }
    pending_tombstones_.clear();
    dirty_ = false;

    if (::stat(path_.c_str(), &st) == 0) {
        disk_mtime_sec_ = st.st_mtim.tv_sec;
        disk_mtime_nsec_ = st.st_mtim.tv_nsec;
        disk_size_ = st.st_size;
    }
    rebuild_indices();
    return true;
}

} // namespace flypy
