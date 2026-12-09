#include "core/dictionary.hpp"
#include "core/platform_nosudo.hpp"
#include "core/shuangpin.hpp"
#include "core/utf8.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace flypy;

namespace {

struct RawLexItem {
    std::string word;
    std::vector<SyllableId> syllables;
    std::int16_t log10_prob_centi = -1000;
    std::int16_t backoff_centi = -15;
    std::uint32_t vocab_id = 0;
};

struct BuilderTrieNode {
    std::map<SyllableId, std::uint32_t> children;
    std::vector<WordId> words;
};

std::int16_t clamp_centi(double v) {
    const long r = std::lround(v * 100.0);
    if (r < -32000) return -32000;
    if (r > 32000) return 32000;
    return static_cast<std::int16_t>(r);
}

std::int32_t clamp_int12(double v) {
    const long r = std::lround(v * 100.0);
    if (r < -2048) return -2048;
    if (r > 2047) return 2047;
    return static_cast<std::int32_t>(r);
}

void align_buffer(std::vector<std::byte>& buf, std::size_t align) {
    while ((buf.size() % align) != 0) {
        buf.push_back(std::byte{0});
    }
}

template <typename T>
void append_le(std::vector<std::byte>& buf, T val) {
    const std::size_t old = buf.size();
    buf.resize(old + sizeof(T));
    write_le<T>(buf.data() + old, val);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "Usage: flypy_dict_gen <lexicon.tsv> <bigrams.tsv> <out_sys.dict>\n";
        return 1;
    }

    const std::string lexicon_path = argv[1];
    const std::string bigrams_path = argv[2];
    const std::string output_path = argv[3];

    std::ifstream lex_in(lexicon_path);
    if (!lex_in.is_open()) {
        std::cerr << "Failed to open lexicon: " << lexicon_path << "\n";
        return 1;
    }

    std::vector<RawLexItem> items;
    items.reserve(130000);
    std::unordered_map<std::string, std::uint32_t> vocab_map;
    vocab_map.reserve(120000);

    std::string line;
    std::size_t line_no = 0;
    while (std::getline(lex_in, line)) {
        ++line_no;
        if (line.empty() || line[0] == '#') continue;

        const auto t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const auto t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        const auto t3 = line.find('\t', t2 + 1);

        std::string word = line.substr(0, t1);
        std::string py_str = line.substr(t1 + 1, t2 - (t1 + 1));
        std::string prob_str = (t3 == std::string::npos)
                                   ? line.substr(t2 + 1)
                                   : line.substr(t2 + 1, t3 - (t2 + 1));
        std::string bo_str = (t3 == std::string::npos) ? "-0.15" : line.substr(t3 + 1);

        if (word.empty() || word.size() > 64 || !utf8::is_valid(word)) continue;

        std::vector<SyllableId> syls;
        std::string_view rem(py_str);
        bool ok = true;
        while (!rem.empty()) {
            const auto ap = rem.find('\'');
            const std::string_view tok = (ap == std::string_view::npos) ? rem : rem.substr(0, ap);
            const SyllableId sid = ShuangpinTable::find_syllable(tok);
            if (sid == kInvalidSyllable) {
                std::cerr << "Invalid syllable '" << tok << "' at line " << line_no << "\n";
                ok = false;
                break;
            }
            syls.push_back(sid);
            if (ap == std::string_view::npos) break;
            rem.remove_prefix(ap + 1);
        }
        if (!ok || syls.empty() || syls.size() > 32) continue;

        std::uint32_t vid = 0;
        auto vit = vocab_map.find(word);
        if (vit == vocab_map.end()) {
            vid = static_cast<std::uint32_t>(vocab_map.size());
            vocab_map.emplace(word, vid);
        } else {
            vid = vit->second;
        }

        RawLexItem item;
        item.word = std::move(word);
        item.syllables = std::move(syls);
        item.log10_prob_centi = clamp_centi(std::strtod(prob_str.c_str(), nullptr));
        item.backoff_centi = clamp_centi(std::strtod(bo_str.c_str(), nullptr));
        item.vocab_id = vid;
        items.push_back(std::move(item));
    }

    if (items.empty()) {
        std::cerr << "No valid lexicon entries loaded!\n";
        return 1;
    }
    if (vocab_map.size() >= (1u << 20)) {
        std::cerr << "Vocab size exceeds 20-bit CSR packing limit: " << vocab_map.size() << "\n";
        return 1;
    }

    // Sort items deterministically by descending probability so lower WordIds tend to be higher prob
    std::sort(items.begin(), items.end(), [](const RawLexItem& a, const RawLexItem& b) {
        if (a.log10_prob_centi != b.log10_prob_centi) {
            return a.log10_prob_centi > b.log10_prob_centi;
        }
        if (a.word != b.word) return a.word < b.word;
        return a.syllables < b.syllables;
    });

    const auto word_count = static_cast<std::uint32_t>(items.size());
    const auto vocab_count = static_cast<std::uint32_t>(vocab_map.size());

    // Build Syllable Pool, UTF-8 Pool, WordRecords, Flat Trie, and Abbreviation Index
    std::vector<std::uint16_t> syl_pool;
    syl_pool.reserve(items.size() * 2);

    std::string utf8_pool;
    utf8_pool.reserve(items.size() * 8);
    std::unordered_map<std::string, std::uint32_t> utf8_offset_cache;
    utf8_offset_cache.reserve(vocab_count);

    std::vector<BinaryWordRecord> word_records(word_count);
    std::vector<BuilderTrieNode> b_trie(1); // Node 0 = root
    b_trie.reserve(items.size());

    std::unordered_map<std::uint64_t, std::vector<std::pair<std::int32_t, WordId>>> abbrev_buckets;
    abbrev_buckets.reserve(65536);

    for (WordId wid = 0; wid < word_count; ++wid) {
        const auto& it = items[wid];

        std::uint32_t u_off = 0;
        auto uit = utf8_offset_cache.find(it.word);
        if (uit == utf8_offset_cache.end()) {
            u_off = static_cast<std::uint32_t>(utf8_pool.size());
            utf8_pool.append(it.word);
            utf8_offset_cache.emplace(it.word, u_off);
        } else {
            u_off = uit->second;
        }

        const auto s_off = static_cast<std::uint32_t>(syl_pool.size());
        for (SyllableId sid : it.syllables) {
            syl_pool.push_back(sid);
        }

        BinaryWordRecord rec{};
        rec.utf8_offset = u_off;
        rec.syl_offset = s_off;
        rec.vocab_id = it.vocab_id;
        rec.log10_prob_centi = it.log10_prob_centi;
        rec.backoff_centi = it.backoff_centi;
        rec.utf8_len = static_cast<std::uint16_t>(it.word.size());
        rec.syl_len = static_cast<std::uint8_t>(it.syllables.size());
        rec.flags = 0;
        word_records[wid] = rec;

        // Insert into Syllable Trie
        std::uint32_t cur = 0;
        for (SyllableId sid : it.syllables) {
            auto cit = b_trie[cur].children.find(sid);
            if (cit == b_trie[cur].children.end()) {
                const auto nxt = static_cast<std::uint32_t>(b_trie.size());
                b_trie[cur].children.emplace(sid, nxt);
                b_trie.emplace_back();
                cur = nxt;
            } else {
                cur = cit->second;
            }
        }
        b_trie[cur].words.push_back(wid);

        // Insert multi-syllable words (2..8 syllables) into initial abbreviation index
        if (it.syllables.size() >= 2 && it.syllables.size() <= kMaxAbbrevLen) {
            const std::uint64_t akey = ShuangpinTable::pack_syllable_initials(it.syllables);
            if (akey != 0) {
                abbrev_buckets[akey].emplace_back(it.log10_prob_centi, wid);
            }
        }
    }

    // Flatten Trie nodes, edges, and node word lists
    std::vector<BinaryTrieNode> flat_nodes(b_trie.size());
    std::vector<BinaryTrieEdge> flat_edges;
    flat_edges.reserve(b_trie.size());
    std::vector<std::uint32_t> flat_trie_words;
    flat_trie_words.reserve(word_count);

    for (std::size_t idx = 0; idx < b_trie.size(); ++idx) {
        auto& bn = b_trie[idx];
        // Sort words at each Trie node descending by probability
        std::sort(bn.words.begin(), bn.words.end(), [&](WordId a, WordId b) {
            if (items[a].log10_prob_centi != items[b].log10_prob_centi) {
                return items[a].log10_prob_centi > items[b].log10_prob_centi;
            }
            return a < b;
        });

        BinaryTrieNode fn{};
        fn.edge_begin = static_cast<std::uint32_t>(flat_edges.size());
        for (const auto& [sid, child] : bn.children) {
            flat_edges.push_back(BinaryTrieEdge{
                .syllable_id = sid,
                .reserved = 0,
                .target_node = child,
            });
        }
        fn.edge_end = static_cast<std::uint32_t>(flat_edges.size());

        fn.word_begin = static_cast<std::uint32_t>(flat_trie_words.size());
        for (WordId wid : bn.words) {
            flat_trie_words.push_back(wid);
        }
        fn.word_end = static_cast<std::uint32_t>(flat_trie_words.size());
        flat_nodes[idx] = fn;
    }

    // Flatten abbreviation entries (keep top 16 words per abbreviation signature)
    std::vector<BinaryAbbrevEntry> flat_abbrevs;
    flat_abbrevs.reserve(abbrev_buckets.size() * 3);
    for (auto& [akey, vec] : abbrev_buckets) {
        std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) {
            if (a.first != b.first) return a.first > b.first;
            return a.second < b.second;
        });
        const std::size_t keep = std::min<std::size_t>(vec.size(), 16);
        for (std::size_t i = 0; i < keep; ++i) {
            flat_abbrevs.push_back(BinaryAbbrevEntry{
                .packed_key = akey,
                .word_id = vec[i].second,
                .score_centi = vec[i].first,
            });
        }
    }
    std::sort(flat_abbrevs.begin(), flat_abbrevs.end(), [](const BinaryAbbrevEntry& a, const BinaryAbbrevEntry& b) {
        if (a.packed_key != b.packed_key) return a.packed_key < b.packed_key;
        if (a.score_centi != b.score_centi) return a.score_centi > b.score_centi;
        return a.word_id < b.word_id;
    });

    // Build sorted UTF-8 reverse index
    std::vector<std::uint32_t> utf8_rev(word_count);
    for (std::uint32_t i = 0; i < word_count; ++i) utf8_rev[i] = i;
    std::sort(utf8_rev.begin(), utf8_rev.end(), [&](std::uint32_t a, std::uint32_t b) {
        if (items[a].word != items[b].word) return items[a].word < items[b].word;
        return items[a].log10_prob_centi > items[b].log10_prob_centi;
    });

    // Load signed bigrams and build CSR matrix over vocab_id
    std::vector<std::vector<std::pair<std::uint32_t, std::int32_t>>> bi_adj(vocab_count);
    {
        std::ifstream bi_in(bigrams_path);
        if (!bi_in.is_open()) {
            std::cerr << "Failed to open bigrams: " << bigrams_path << "\n";
            return 1;
        }
        while (std::getline(bi_in, line)) {
            if (line.empty() || line[0] == '#') continue;
            const auto t1 = line.find('\t');
            if (t1 == std::string::npos) continue;
            const auto t2 = line.find('\t', t1 + 1);
            if (t2 == std::string::npos) continue;
            const std::string w1 = line.substr(0, t1);
            const std::string w2 = line.substr(t1 + 1, t2 - (t1 + 1));
            const double delta = std::strtod(line.c_str() + t2 + 1, nullptr);

            auto it1 = vocab_map.find(w1);
            auto it2 = vocab_map.find(w2);
            if (it1 == vocab_map.end() || it2 == vocab_map.end()) continue;
            const std::int32_t dc = clamp_int12(delta);
            if (dc == 0) continue;
            bi_adj[it1->second].emplace_back(it2->second, dc);
        }
    }

    std::vector<std::uint32_t> bi_rows(vocab_count + 1, 0);
    std::vector<std::uint32_t> bi_edges;
    bi_edges.reserve(210000);
    for (std::uint32_t v = 0; v < vocab_count; ++v) {
        auto& adj = bi_adj[v];
        std::sort(adj.begin(), adj.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
        adj.erase(std::unique(adj.begin(), adj.end(), [](const auto& a, const auto& b) {
                      return a.first == b.first;
                  }),
                  adj.end());
        bi_rows[v] = static_cast<std::uint32_t>(bi_edges.size());
        for (const auto& [target_v, dc] : adj) {
            const std::uint32_t packed =
                (target_v & 0xFFFFFu) |
                ((static_cast<std::uint32_t>(static_cast<std::int32_t>(dc)) & 0xFFFu) << 20);
            bi_edges.push_back(packed);
        }
    }
    bi_rows[vocab_count] = static_cast<std::uint32_t>(bi_edges.size());

    // Serialize entire binary file with 16-byte section alignment
    std::vector<std::byte> out;
    out.resize(sizeof(BinaryDictHeader), std::byte{0});

    BinaryDictHeader hdr{};
    hdr.magic = kDictMagic;
    hdr.version = kDictVersion;
    hdr.word_count = word_count;
    hdr.vocab_count = vocab_count;
    hdr.trie_node_count = static_cast<std::uint32_t>(flat_nodes.size());
    hdr.trie_edge_count = static_cast<std::uint32_t>(flat_edges.size());
    hdr.trie_word_id_count = static_cast<std::uint32_t>(flat_trie_words.size());
    hdr.abbrev_count = static_cast<std::uint32_t>(flat_abbrevs.size());
    hdr.bigram_edge_count = static_cast<std::uint32_t>(bi_edges.size());

    align_buffer(out, 16);
    hdr.words_offset = static_cast<std::uint32_t>(out.size());
    for (const auto& r : word_records) {
        append_le<std::uint32_t>(out, r.utf8_offset);
        append_le<std::uint32_t>(out, r.syl_offset);
        append_le<std::uint32_t>(out, r.vocab_id);
        append_le<std::int16_t>(out, r.log10_prob_centi);
        append_le<std::int16_t>(out, r.backoff_centi);
        append_le<std::uint16_t>(out, r.utf8_len);
        append_le<std::uint8_t>(out, r.syl_len);
        append_le<std::uint8_t>(out, r.flags);
    }

    align_buffer(out, 16);
    hdr.trie_nodes_offset = static_cast<std::uint32_t>(out.size());
    for (const auto& n : flat_nodes) {
        append_le<std::uint32_t>(out, n.edge_begin);
        append_le<std::uint32_t>(out, n.edge_end);
        append_le<std::uint32_t>(out, n.word_begin);
        append_le<std::uint32_t>(out, n.word_end);
    }

    align_buffer(out, 16);
    hdr.trie_edges_offset = static_cast<std::uint32_t>(out.size());
    for (const auto& e : flat_edges) {
        append_le<std::uint16_t>(out, e.syllable_id);
        append_le<std::uint16_t>(out, e.reserved);
        append_le<std::uint32_t>(out, e.target_node);
    }

    align_buffer(out, 16);
    hdr.trie_words_offset = static_cast<std::uint32_t>(out.size());
    for (std::uint32_t wid : flat_trie_words) {
        append_le<std::uint32_t>(out, wid);
    }

    align_buffer(out, 16);
    hdr.abbrev_offset = static_cast<std::uint32_t>(out.size());
    for (const auto& ab : flat_abbrevs) {
        append_le<std::uint64_t>(out, ab.packed_key);
        append_le<std::uint32_t>(out, ab.word_id);
        append_le<std::int32_t>(out, ab.score_centi);
    }

    align_buffer(out, 16);
    hdr.utf8_rev_offset = static_cast<std::uint32_t>(out.size());
    for (std::uint32_t wid : utf8_rev) {
        append_le<std::uint32_t>(out, wid);
    }

    align_buffer(out, 16);
    hdr.bigram_rows_offset = static_cast<std::uint32_t>(out.size());
    for (std::uint32_t r : bi_rows) {
        append_le<std::uint32_t>(out, r);
    }

    align_buffer(out, 16);
    hdr.bigram_edges_offset = static_cast<std::uint32_t>(out.size());
    for (std::uint32_t e : bi_edges) {
        append_le<std::uint32_t>(out, e);
    }

    align_buffer(out, 16);
    hdr.syl_pool_offset = static_cast<std::uint32_t>(out.size());
    for (std::uint16_t sid : syl_pool) {
        append_le<std::uint16_t>(out, sid);
    }

    align_buffer(out, 16);
    hdr.utf8_pool_offset = static_cast<std::uint32_t>(out.size());
    const std::size_t u_pos = out.size();
    out.resize(u_pos + utf8_pool.size());
    std::memcpy(out.data() + u_pos, utf8_pool.data(), utf8_pool.size());
    align_buffer(out, 16);

    hdr.payload_crc32 = compute_crc32(std::span<const std::byte>(out).subspan(sizeof(BinaryDictHeader)));

    // Write header fields explicitly in little-endian
    auto* hp = out.data();
    write_le<std::uint32_t>(hp + 0, hdr.magic);
    write_le<std::uint32_t>(hp + 4, hdr.version);
    write_le<std::uint32_t>(hp + 8, hdr.word_count);
    write_le<std::uint32_t>(hp + 12, hdr.vocab_count);
    write_le<std::uint32_t>(hp + 16, hdr.trie_node_count);
    write_le<std::uint32_t>(hp + 20, hdr.trie_edge_count);
    write_le<std::uint32_t>(hp + 24, hdr.trie_word_id_count);
    write_le<std::uint32_t>(hp + 28, hdr.abbrev_count);
    write_le<std::uint32_t>(hp + 32, hdr.bigram_edge_count);
    write_le<std::uint32_t>(hp + 36, hdr.payload_crc32);
    write_le<std::uint32_t>(hp + 40, hdr.words_offset);
    write_le<std::uint32_t>(hp + 44, hdr.trie_nodes_offset);
    write_le<std::uint32_t>(hp + 48, hdr.trie_edges_offset);
    write_le<std::uint32_t>(hp + 52, hdr.trie_words_offset);
    write_le<std::uint32_t>(hp + 56, hdr.abbrev_offset);
    write_le<std::uint32_t>(hp + 60, hdr.utf8_rev_offset);
    write_le<std::uint32_t>(hp + 64, hdr.bigram_rows_offset);
    write_le<std::uint32_t>(hp + 68, hdr.bigram_edges_offset);
    write_le<std::uint32_t>(hp + 72, hdr.syl_pool_offset);
    write_le<std::uint32_t>(hp + 76, hdr.utf8_pool_offset);

    std::ofstream fout(output_path, std::ios::binary | std::ios::trunc);
    if (!fout.is_open()) {
        std::cerr << "Failed to open output file: " << output_path << "\n";
        return 1;
    }
    fout.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
    fout.flush();
    if (!fout.good()) {
        std::cerr << "Error writing output dictionary: " << output_path << "\n";
        return 1;
    }

    std::cout << "[flypy_dict_gen] Compiled " << word_count << " entries (" << vocab_count
              << " unique words, " << flat_nodes.size() << " trie nodes, "
              << flat_abbrevs.size() << " abbrevs, " << bi_edges.size() << " bigrams) -> "
              << (out.size() / 1024) << " KB (" << output_path << ")\n";
    return 0;
}
