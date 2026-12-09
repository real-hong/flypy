#include "core/decoder.hpp"
#include "core/utf8.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace flypy {

namespace {

std::string_view final_key_mnemonic(char k) noexcept {
    switch (k) {
        case 'q': return "Q=iu (秋)";
        case 'w': return "W=ei (闱)";
        case 'e': return "E=e (鹅)";
        case 'r': return "R=uan (软)";
        case 't': return "T=ue/üe (月)";
        case 'y': return "Y=un (云)";
        case 'u': return "U=u (梳)";
        case 'i': return "I=i (翅)";
        case 'o': return "O=o/uo (喔)";
        case 'p': return "P=ie (贴)";
        case 'a': return "A=a (啊)";
        case 's': return "S=ong/iong (松)";
        case 'd': return "D=ai (戴)";
        case 'f': return "F=en (奋)";
        case 'g': return "G=eng (更)";
        case 'h': return "H=ang (航)";
        case 'j': return "J=an (安)";
        case 'k': return "K=ing/uai (迎/快)";
        case 'l': return "L=iang/uang (两/王)";
        case 'z': return "Z=ou (奏)";
        case 'x': return "X=ia/ua (夏/蛙)";
        case 'c': return "C=ao (草)";
        case 'v': return "V=ui/ü (追/鱼)";
        case 'b': return "B=in (滨)";
        case 'n': return "N=iao (鸟)";
        case 'm': return "M=ian (眠)";
        default: return {};
    }
}

std::string format_flypy_mnemonic(std::array<char, 2> fk, std::string_view canonical_py) {
    char c1 = fk[0];
    char c2 = fk[1];
    if (c1 >= 'A' && c1 <= 'Z') c1 = static_cast<char>(c1 - 'A' + 'a');
    if (c2 >= 'A' && c2 <= 'Z') c2 = static_cast<char>(c2 - 'A' + 'a');

    const bool is_zero_initial =
        !canonical_py.empty() &&
        (canonical_py[0] == 'a' || canonical_py[0] == 'o' || canonical_py[0] == 'e');

    if (is_zero_initial) {
        const auto up1 = static_cast<char>(c1 - 'a' + 'A');
        const auto up2 = static_cast<char>(c2 - 'a' + 'A');
        if (canonical_py.size() == 1) {
            return std::string("零声母单字母双击 ") + up1 + up2;
        }
        if (canonical_py.size() == 2) {
            return std::string("零声母双字母直打 ") + up1 + up2;
        }
        return std::string("零声母首字母 ") + up1 + " + 韵母键 " + std::string(final_key_mnemonic(c2));
    }

    std::string ini_desc;
    if (c1 == 'v') {
        ini_desc = "V=zh (追)";
    } else if (c1 == 'i') {
        ini_desc = "I=ch (翅)";
    } else if (c1 == 'u') {
        ini_desc = "U=sh (梳)";
    } else if (c1 >= 'a' && c1 <= 'z') {
        const auto up1 = static_cast<char>(c1 - 'a' + 'A');
        ini_desc = std::string(1, up1) + "=声母" + std::string(1, c1);
    }

    const std::string_view fin_desc = final_key_mnemonic(c2);
    if (ini_desc.empty() || fin_desc.empty()) return {};
    return ini_desc + " + " + std::string(fin_desc);
}

} // namespace

namespace {

struct SpanWord {
    std::size_t begin_pos = 0;
    std::size_t end_pos = 0;
    WordId sys_word_id = kInvalidWordId;
    std::uint32_t vocab_id = kInvalidWordId;
    std::string text;
    float score = -20.0f;   // Unigram log10 prob + user boost
    float backoff = -0.15f;
    std::uint8_t syl_count = 1;
    bool used_abbrev_edge = false;
    bool from_user = false;
};

struct BeamState {
    float score = 0.0f;
    std::string text;
    std::uint32_t last_vocab_id = kInvalidWordId;
    float last_backoff = 0.0f;
    std::uint16_t segments = 0;
    bool any_user = false;
};

struct TrieWalkFrame {
    std::size_t pos;
    std::uint32_t trie_node;
    std::uint8_t depth;
    bool used_abbrev;
};

} // namespace

std::vector<Candidate>
BigramBeamDecoder::decode(std::string_view sub_code, const DecodeContext& ctx) const {
    std::vector<Candidate> result;
    if (sub_code.empty() || !sys_dict_.is_loaded()) {
        return result;
    }

    const RawOffsetLattice lat = ShuangpinTable::build_lattice(sub_code);
    const std::size_t M = sub_code.size();
    if (lat.start_pos >= M) {
        return result;
    }

    // Pre-index UserDictionary boosts for spans present in `sub_code`
    // span_spans[i] holds all lexical/user words starting at byte offset `i`
    std::vector<std::vector<SpanWord>> spans_at(M);

    // Remember all first-syllable Trie nodes starting at `lat.start_pos` for 100% single-char reachability
    std::vector<std::pair<std::uint32_t, std::size_t>> first_syl_nodes;
    bool first_syl_is_abbrev = false;

    std::vector<TrieWalkFrame> stack;
    stack.reserve(64);
    std::vector<WordId> tmp_wids;
    tmp_wids.reserve(32);

    for (std::size_t start = lat.start_pos; start < M; ++start) {
        if (lat.edges_from[start].empty()) continue;

        // Deduplicate (end_pos, trie_node) reached from `start`
        struct ReachedNode {
            std::size_t end_pos;
            std::uint32_t node;
            std::uint8_t depth;
            bool used_abbrev;
        };
        std::vector<ReachedNode> reached;
        reached.reserve(32);

        stack.clear();
        stack.push_back({start, sys_dict_.trie_root(), 0, false});
        std::size_t visited_nodes = 0;
        constexpr std::size_t kMaxTrieVisitsPerStart = 512;

        while (!stack.empty()) {
            const auto cur = stack.back();
            stack.pop_back();

            if (cur.depth >= kMaxSpanSyllables || cur.pos >= M) continue;

            for (const LatticeEdge& edge : lat.edges_from[cur.pos]) {
                if (!edge.is_abbrev) {
                    const std::uint32_t nxt = sys_dict_.trie_step(cur.trie_node, edge.syllable_id);
                    if (nxt != kInvalidWordId) {
                        const auto nd = static_cast<std::uint8_t>(cur.depth + 1);
                        const bool ua = cur.used_abbrev;
                        reached.push_back({edge.end_pos, nxt, nd, ua});
                        stack.push_back({edge.end_pos, nxt, nd, ua});
                    }
                } else {
                    if (!ctx.enable_abbrev && edge.end_pos < M && cur.pos > lat.start_pos) {
                        continue;
                    }
                    const auto syls = ShuangpinTable::syllables_for_initial_key(edge.initial_key);
                    for (SyllableId sid : syls) {
                        const std::uint32_t nxt = sys_dict_.trie_step(cur.trie_node, sid);
                        if (nxt != kInvalidWordId) {
                            const auto nd = static_cast<std::uint8_t>(cur.depth + 1);
                            reached.push_back({edge.end_pos, nxt, nd, true});
                            ++visited_nodes;
                            // Bound 1-key wildcard expansion per start offset while keeping multi-initial paths connected
                            if (ctx.enable_abbrev && edge.end_pos < M && visited_nodes < kMaxTrieVisitsPerStart) {
                                stack.push_back({edge.end_pos, nxt, nd, true});
                            }
                        }
                    }
                }
            }
        }

        // Deduplicate reached Trie nodes at identical end_pos (preferring !used_abbrev)
        std::sort(reached.begin(), reached.end(), [](const ReachedNode& a, const ReachedNode& b) {
            if (a.end_pos != b.end_pos) return a.end_pos < b.end_pos;
            if (a.node != b.node) return a.node < b.node;
            return static_cast<int>(a.used_abbrev) < static_cast<int>(b.used_abbrev);
        });
        reached.erase(std::unique(reached.begin(), reached.end(), [](const ReachedNode& a, const ReachedNode& b) {
                          return a.end_pos == b.end_pos && a.node == b.node;
                      }),
                      reached.end());

        auto& out_spans = spans_at[start];

        // Collect UserDictionary exact matches starting at `start`
        if (user_dict_ != nullptr) {
            // Check every distinct end_pos reachable via SystemDictionary Trie OR 2-key Shuangpin lattice spans
            std::vector<std::size_t> candidate_ends;
            for (const auto& rn : reached) candidate_ends.push_back(rn.end_pos);
            if (start == lat.start_pos) candidate_ends.push_back(M);

            std::vector<std::uint8_t> seen_ep(M + 1, 0);
            std::vector<std::pair<std::size_t, std::uint8_t>> lp_q;
            lp_q.emplace_back(start, 0);
            std::size_t qh = 0;
            while (qh < lp_q.size()) {
                const auto [p, d] = lp_q[qh++];
                if (d >= 12 || p >= M) continue;
                for (const LatticeEdge& le : lat.edges_from[p]) {
                    if (!le.is_abbrev && le.end_pos <= M && !seen_ep[le.end_pos]) {
                        seen_ep[le.end_pos] = 1;
                        candidate_ends.push_back(le.end_pos);
                        lp_q.emplace_back(le.end_pos, static_cast<std::uint8_t>(d + 1));
                    }
                }
            }

            std::sort(candidate_ends.begin(), candidate_ends.end());
            candidate_ends.erase(std::unique(candidate_ends.begin(), candidate_ends.end()), candidate_ends.end());

            for (std::size_t ep : candidate_ends) {
                const std::string norm = UserDictionary::normalize_code(sub_code.substr(start, ep - start));
                if (norm.empty()) continue;
                for (const UserDictEntry* ue : user_dict_->lookup_exact(norm)) {
                    const float uboost = user_dict_->compute_boost(*ue);
                    std::uint32_t vid = kInvalidWordId;
                    float base_prob = -3.85f;
                    float bo = -0.20f;
                    const auto sys_matches = sys_dict_.lookup_by_utf8(ue->word);
                    if (!sys_matches.empty()) {
                        const auto rec = sys_dict_.word_record(sys_matches[0]);
                        vid = rec.vocab_id;
                        base_prob = static_cast<float>(rec.log10_prob_centi) * 0.01f;
                        bo = static_cast<float>(rec.backoff_centi) * 0.01f;
                    }
                    out_spans.push_back(SpanWord{
                        .begin_pos = start,
                        .end_pos = ep,
                        .sys_word_id = kInvalidWordId,
                        .vocab_id = vid,
                        .text = ue->word,
                        .score = base_prob + uboost,
                        .backoff = bo,
                        .syl_count = static_cast<std::uint8_t>( std::max<std::size_t>(1, norm.size() / 2) ),
                        .used_abbrev_edge = false,
                        .from_user = true,
                    });
                }
            }
        }

        for (const auto& rn : reached) {
            if (start == lat.start_pos && rn.depth == 1) {
                first_syl_nodes.emplace_back(rn.node, rn.end_pos);
                if (rn.used_abbrev) first_syl_is_abbrev = true;
            }
            // Pull top 12 candidates per Trie node for Beam Viterbi & multi-char prefix pools
            // (If full-span exact match start..M, pull up to 64 so rich homophone words are shown!)
            const std::size_t pull_limit =
                (start == lat.start_pos && rn.depth >= 2) ? 64 : 12;
            tmp_wids.clear();
            sys_dict_.collect_node_words(rn.node, pull_limit, tmp_wids);
            for (WordId wid : tmp_wids) {
                const auto rec = sys_dict_.word_record(wid);
                const std::string_view wtxt = sys_dict_.word_text(rec);
                out_spans.push_back(SpanWord{
                    .begin_pos = start,
                    .end_pos = rn.end_pos,
                    .sys_word_id = wid,
                    .vocab_id = rec.vocab_id,
                    .text = std::string(wtxt),
                    .score = static_cast<float>(rec.log10_prob_centi) * 0.01f,
                    .backoff = static_cast<float>(rec.backoff_centi) * 0.01f,
                    .syl_count = rec.syl_len,
                    .used_abbrev_edge = rn.used_abbrev,
                    .from_user = false,
                });
            }
        }

        // Deduplicate identical (end_pos, text) keeping highest score (so UserDictionary boost overrides raw sys score)
        std::sort(out_spans.begin(), out_spans.end(), [](const SpanWord& a, const SpanWord& b) {
            if (a.end_pos != b.end_pos) return a.end_pos < b.end_pos;
            if (a.text != b.text) return a.text < b.text;
            if (a.score != b.score) return a.score > b.score;
            return static_cast<int>(a.from_user) > static_cast<int>(b.from_user);
        });
        out_spans.erase(std::unique(out_spans.begin(), out_spans.end(), [](const SpanWord& a, const SpanWord& b) {
                            return a.end_pos == b.end_pos && a.text == b.text;
                        }),
                        out_spans.end());
    }

    // ========================================================================
    // Run Pruned Top-K Bigram Beam Viterbi over byte positions [lat.start_pos .. M]
    // ========================================================================
    std::vector<std::vector<BeamState>> beam(M + 1);
    beam[lat.start_pos].push_back(BeamState{
        .score = 0.0f,
        .text = {},
        .last_vocab_id = ctx.prev_vocab_id,
        .last_backoff = ctx.prev_backoff,
        .segments = 0,
        .any_user = false,
    });

    constexpr float kExtraSegmentPenalty = 0.14f;
    constexpr float kAbbrevEdgePenalty = 0.65f;

    for (std::size_t pos = lat.start_pos; pos < M; ++pos) {
        if (beam[pos].empty() || spans_at[pos].empty()) continue;

        // Sort spans_at[pos] descending by score and cap per-(pos, end_pos) fanout in DP to top 8
        std::sort(spans_at[pos].begin(), spans_at[pos].end(), [](const SpanWord& a, const SpanWord& b) {
            if (a.end_pos != b.end_pos) return a.end_pos < b.end_pos;
            return a.score > b.score;
        });

        std::size_t cur_ep = 0;
        std::size_t ep_cnt = 0;
        for (const SpanWord& sw : spans_at[pos]) {
            if (sw.end_pos != cur_ep) {
                cur_ep = sw.end_pos;
                ep_cnt = 0;
            }
            if (++ep_cnt > 8) continue;

            for (const BeamState& st : beam[pos]) {
                float trans = 0.0f;
                if (st.last_vocab_id != kInvalidWordId && sw.vocab_id != kInvalidWordId) {
                    trans = sys_dict_.transition_delta(st.last_vocab_id, st.last_backoff, sw.vocab_id);
                }
                const float seg_pen = (st.segments > 0) ? kExtraSegmentPenalty : 0.0f;
                const float abb_pen = sw.used_abbrev_edge ? kAbbrevEdgePenalty : 0.0f;
                const float cand_score = st.score + sw.score + trans - seg_pen - abb_pen;

                auto& target_beam = beam[sw.end_pos];
                BeamState nxt;
                nxt.score = cand_score;
                nxt.text.reserve(st.text.size() + sw.text.size());
                nxt.text.append(st.text);
                nxt.text.append(sw.text);
                nxt.last_vocab_id = sw.vocab_id;
                nxt.last_backoff = sw.backoff;
                nxt.segments = static_cast<std::uint16_t>(st.segments + 1);
                nxt.any_user = st.any_user || sw.from_user;
                target_beam.push_back(std::move(nxt));
            }
        }

        // Prune modified future beams only lazily when reached; prune `beam[pos+1]` next iteration
        for (std::size_t next_p = pos + 1; next_p <= M; ++next_p) {
            auto& tb = beam[next_p];
            if (tb.size() <= kBeamWidth) continue;
            std::sort(tb.begin(), tb.end(), [](const BeamState& a, const BeamState& b) {
                if (a.score != b.score) return a.score > b.score;
                return a.segments < b.segments;
            });
            // Keep distinct text paths up to kBeamWidth
            std::vector<BeamState> pruned;
            pruned.reserve(kBeamWidth);
            for (auto& s : tb) {
                bool dup = false;
                for (const auto& kept : pruned) {
                    if (kept.text == s.text) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    pruned.push_back(std::move(s));
                    if (pruned.size() >= kBeamWidth) break;
                }
            }
            tb = std::move(pruned);
        }
    }

    // Ensure beam[M] is sorted even if size <= kBeamWidth
    if (!beam[M].empty()) {
        std::sort(beam[M].begin(), beam[M].end(), [](const BeamState& a, const BeamState& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.segments < b.segments;
        });
    }

    // ========================================================================
    // Assemble Final Layered Candidates (Deduplicated by UTF-8 text)
    // ========================================================================
    std::unordered_set<std::string> seen_texts;
    seen_texts.reserve(128);

    auto push_unique = [&](Candidate&& c) {
        if (c.text.empty()) return;
        if (seen_texts.insert(c.text).second) {
            result.push_back(std::move(c));
        }
    };

    // Layer 1 & 2 Unified by Score: Full-span exact words + Top Bigram Beam sentences + Whole-Word Abbreviations!
    // Ranking by true log-probability ensures:
    //   - Valid 2-key Shuangpin words/sentences (e.g. "xnhe" -> "小鹤" -4.5) beat 4-char abbrevs (-5.0 - 1.15 = -6.15),
    //   - Whole-word abbreviations (e.g. "xhup" -> "小鹤双拼" -3.75 - 1.15 = -4.90) beat fragmented 1-key gibberish
    //     paths like "相互篇" (-11.5)!
    std::vector<Candidate> full_span_pool;
    for (const BeamState& bs : beam[M]) {
        full_span_pool.push_back(Candidate{
            .text = bs.text,
            .consumed_raw_len = M,
            .last_vocab_id = bs.last_vocab_id,
            .last_backoff = bs.last_backoff,
            .score = bs.score,
            .kind = (bs.segments <= 1) ? CandidateKind::ExactWord : CandidateKind::Sentence,
            .from_user_dict = bs.any_user,
        });
    }
    for (const SpanWord& sw : spans_at[lat.start_pos]) {
        if (sw.end_pos == M && sw.syl_count >= 2) {
            float trans = 0.0f;
            if (ctx.prev_vocab_id != kInvalidWordId && sw.vocab_id != kInvalidWordId) {
                trans = sys_dict_.transition_delta(ctx.prev_vocab_id, ctx.prev_backoff, sw.vocab_id);
            }
            full_span_pool.push_back(Candidate{
                .text = sw.text,
                .consumed_raw_len = M,
                .last_vocab_id = sw.vocab_id,
                .last_backoff = sw.backoff,
                .score = sw.score + trans - (sw.used_abbrev_edge ? kAbbrevEdgePenalty : 0.0f),
                .kind = CandidateKind::ExactWord,
                .from_user_dict = sw.from_user,
            });
        }
    }
    if (ctx.enable_abbrev && lat.whole_word_abbrev_key != 0) {
        constexpr float kWholeAbbrevPenalty = 1.15f;
        if (user_dict_ != nullptr) {
            for (const UserDictEntry* ue : user_dict_->lookup_abbreviation(lat.whole_word_abbrev_key, 8)) {
                full_span_pool.push_back(Candidate{
                    .text = ue->word,
                    .consumed_raw_len = M,
                    .last_vocab_id = kInvalidWordId,
                    .last_backoff = 0.0f,
                    .score = -3.85f + user_dict_->compute_boost(*ue) - kWholeAbbrevPenalty,
                    .kind = CandidateKind::AbbrevWord,
                    .from_user_dict = true,
                });
            }
        }
        tmp_wids.clear();
        sys_dict_.lookup_abbreviation(lat.whole_word_abbrev_key, 16, tmp_wids);
        for (WordId wid : tmp_wids) {
            const auto rec = sys_dict_.word_record(wid);
            full_span_pool.push_back(Candidate{
                .text = std::string(sys_dict_.word_text(rec)),
                .consumed_raw_len = M,
                .last_vocab_id = rec.vocab_id,
                .last_backoff = static_cast<float>(rec.backoff_centi) * 0.01f,
                .score = static_cast<float>(rec.log10_prob_centi) * 0.01f - kWholeAbbrevPenalty,
                .kind = CandidateKind::AbbrevWord,
                .from_user_dict = false,
            });
        }
    }
    std::sort(full_span_pool.begin(), full_span_pool.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) return a.score > b.score;
        return static_cast<int>(a.from_user_dict) > static_cast<int>(b.from_user_dict);
    });
    for (auto& c : full_span_pool) {
        push_unique(std::move(c));
    }

    // Layer 3: Multi-syllable prefix words starting at `lat.start_pos` (2 <= syl_count, end_pos < M)
    // Allows natural step-by-step partial selection (e.g. choosing "小鹤" when typing "xnheulpb")
    std::vector<Candidate> prefix_pool;
    for (const SpanWord& sw : spans_at[lat.start_pos]) {
        if (sw.end_pos < M && sw.syl_count >= 2) {
            float trans = 0.0f;
            if (ctx.prev_vocab_id != kInvalidWordId && sw.vocab_id != kInvalidWordId) {
                trans = sys_dict_.transition_delta(ctx.prev_vocab_id, ctx.prev_backoff, sw.vocab_id);
            }
            // Prefer longer prefix matches first, then higher log-prob
            const float len_bonus = static_cast<float>(sw.syl_count) * 1.25f;
            prefix_pool.push_back(Candidate{
                .text = sw.text,
                .consumed_raw_len = sw.end_pos,
                .last_vocab_id = sw.vocab_id,
                .last_backoff = sw.backoff,
                .score = sw.score + trans + len_bonus,
                .kind = CandidateKind::PrefixWord,
                .from_user_dict = sw.from_user,
            });
        }
    }
    std::sort(prefix_pool.begin(), prefix_pool.end(), [](const Candidate& a, const Candidate& b) {
        if (a.consumed_raw_len != b.consumed_raw_len) return a.consumed_raw_len > b.consumed_raw_len;
        return a.score > b.score;
    });
    for (auto& c : prefix_pool) {
        push_unique(std::move(c));
    }

    // Layer 4: All first-syllable words & COMPLETE single-character list (guarantees 100% Hanzi reachability!)
    std::vector<Candidate> single_pool;
    // First include any UserDictionary single-syllable words at `lat.start_pos`
    for (const SpanWord& sw : spans_at[lat.start_pos]) {
        if (sw.from_user && sw.syl_count == 1) {
            float trans = 0.0f;
            if (ctx.prev_vocab_id != kInvalidWordId && sw.vocab_id != kInvalidWordId) {
                trans = sys_dict_.transition_delta(ctx.prev_vocab_id, ctx.prev_backoff, sw.vocab_id);
            }
            single_pool.push_back(Candidate{
                .text = sw.text,
                .consumed_raw_len = sw.end_pos,
                .last_vocab_id = sw.vocab_id,
                .last_backoff = sw.backoff,
                .score = sw.score + trans,
                .kind = (sw.end_pos == M) ? CandidateKind::ExactWord : CandidateKind::SingleChar,
                .from_user_dict = true,
            });
        }
    }

    // Pull ALL words (no truncation!) from `first_syl_nodes` when user typed a single syllable (M <= 3),
    // or top 128 single chars when typing a long multi-syllable sentence
    const std::size_t single_node_limit = (M <= 3 && !first_syl_is_abbrev) ? 4096 : 128;
    for (const auto& [tnode, ep] : first_syl_nodes) {
        tmp_wids.clear();
        sys_dict_.collect_node_words(tnode, single_node_limit, tmp_wids);
        for (WordId wid : tmp_wids) {
            const auto rec = sys_dict_.word_record(wid);
            float trans = 0.0f;
            if (ctx.prev_vocab_id != kInvalidWordId) {
                trans = sys_dict_.transition_delta(ctx.prev_vocab_id, ctx.prev_backoff, rec.vocab_id);
            }
            single_pool.push_back(Candidate{
                .text = std::string(sys_dict_.word_text(rec)),
                .consumed_raw_len = ep,
                .last_vocab_id = rec.vocab_id,
                .last_backoff = static_cast<float>(rec.backoff_centi) * 0.01f,
                .score = static_cast<float>(rec.log10_prob_centi) * 0.01f + trans,
                .kind = (ep == M) ? CandidateKind::ExactWord : CandidateKind::SingleChar,
                .from_user_dict = false,
            });
        }
    }

    std::sort(single_pool.begin(), single_pool.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) return a.score > b.score;
        return static_cast<int>(a.from_user_dict) > static_cast<int>(b.from_user_dict);
    });
    for (auto& c : single_pool) {
        push_unique(std::move(c));
    }

    // Only enforce ctx.max_candidates on multi-syllable inputs; single-syllable inputs keep ALL characters
    // so every rare character in the 9,222+ character set is 100% reachable via paging!
    if (M > 3 && ctx.max_candidates > 0 && result.size() > ctx.max_candidates) {
        result.resize(ctx.max_candidates);
    }
    return result;
}

QueryExplanation BigramBeamDecoder::explain_query(std::string_view query) const {
    QueryExplanation exp;
    exp.input = std::string(query);
    if (query.empty()) return exp;

    bool all_ascii = true;
    for (char c : query) {
        if (static_cast<std::uint8_t>(c) >= 0x80u) {
            all_ascii = false;
            break;
        }
    }

    // 1. Check if `query` is a valid single full-Pinyin syllable (including UTF-8 'ü'/'Ü' such as "lüe", "nü")
    const auto single_py_enc = ShuangpinTable::encode_pinyin(query);
    if (single_py_enc.has_value()) {
        const SyllableId sid = ShuangpinTable::find_syllable(query);
        exp.summary_pinyin = std::string(ShuangpinTable::syllable_info(sid).pinyin);
        exp.summary_flypy.assign(single_py_enc->data(), 2);
        exp.summary_mnemonic = format_flypy_mnemonic(*single_py_enc, exp.summary_pinyin);
    }

    if (all_ascii || single_py_enc.has_value()) {
        // 2. If 2-letter ASCII, also show reverse 2-key Shuangpin -> Pinyin syllable(s)
        if (all_ascii && query.size() == 2) {
            const auto syls = ShuangpinTable::decode_pair(query[0], query[1]);
            if (!syls.empty()) {
                std::string py_list;
                for (std::size_t i = 0; i < syls.size(); ++i) {
                    if (i > 0) py_list += "/";
                    py_list.append(ShuangpinTable::syllable_info(syls[i]).pinyin);
                }
                if (exp.summary_pinyin.empty()) {
                    exp.summary_pinyin = py_list;
                    exp.summary_flypy = std::string(query);
                    exp.summary_mnemonic = format_flypy_mnemonic(
                        {query[0], query[1]}, ShuangpinTable::syllable_info(syls[0]).pinyin);
                } else if (exp.summary_pinyin != py_list) {
                    exp.summary_pinyin += " (2-key decodes to: " + py_list + ")";
                }
            }
        }
        // 3. Decode `query` (or encoded 2-key flypy for UTF-8 'ü' Pinyin) to show top Chinese candidates
        std::string lower_q;
        if (all_ascii) {
            lower_q.reserve(query.size());
            for (char c : query) {
                if (c >= 'A' && c <= 'Z') lower_q.push_back(static_cast<char>(c - 'A' + 'a'));
                else if ((c >= 'a' && c <= 'z') || c == '\'') lower_q.push_back(c);
            }
        } else {
            lower_q = exp.summary_flypy;
        }
        if (!lower_q.empty()) {
            DecodeContext ctx;
            ctx.max_candidates = 16;
            exp.decoded_candidates = decode(lower_q, ctx);
            if (exp.decoded_candidates.size() > 16) {
                exp.decoded_candidates.resize(16);
            }
        }
        return exp;
    }

    // Chinese / mixed UTF-8 query: greedy longest-word match for context-accurate readings + per-char breakdown
    const auto cps = utf8::to_codepoints(query);
    std::vector<std::string> char_strs;
    char_strs.reserve(cps.size());
    for (char32_t cp : cps) {
        char_strs.push_back(utf8::encode_one(cp));
    }

    std::size_t idx = 0;
    while (idx < char_strs.size()) {
        std::size_t matched_len = 0;
        WordId matched_wid = kInvalidWordId;

        const std::size_t max_try = std::min<std::size_t>(8, char_strs.size() - idx);
        for (std::size_t len = max_try; len >= 1; --len) {
            std::string sub;
            for (std::size_t k = 0; k < len; ++k) sub.append(char_strs[idx + k]);
            const auto wids = sys_dict_.lookup_by_utf8(sub);
            if (!wids.empty()) {
                matched_len = len;
                matched_wid = wids[0];
                break;
            }
            if (len == 1) break;
        }

        if (matched_wid != kInvalidWordId) {
            const auto word_syls = sys_dict_.word_syllables(matched_wid);
            for (std::size_t k = 0; k < matched_len; ++k) {
                CharacterQueryInfo cinfo;
                cinfo.character = char_strs[idx + k];

                if (k < word_syls.size()) {
                    const auto& sinfo = ShuangpinTable::syllable_info(word_syls[k]);
                    cinfo.primary_pinyin = std::string(sinfo.pinyin);
                    cinfo.primary_flypy.assign(sinfo.flypy_key.data(), 2);
                }

                // Populate all heteronym readings of this single character
                for (WordId swid : sys_dict_.lookup_by_utf8(cinfo.character)) {
                    const auto ss = sys_dict_.word_syllables(swid);
                    if (ss.size() == 1) {
                        const auto& si = ShuangpinTable::syllable_info(ss[0]);
                        std::string py(si.pinyin);
                        std::string fk(si.flypy_key.data(), 2);
                        bool exists = false;
                        for (const auto& pr : cinfo.all_readings) {
                            if (pr.first == py) { exists = true; break; }
                        }
                        if (!exists) {
                            cinfo.all_readings.emplace_back(std::move(py), std::move(fk));
                        }
                    }
                }
                if (cinfo.primary_pinyin.empty() && !cinfo.all_readings.empty()) {
                    cinfo.primary_pinyin = cinfo.all_readings[0].first;
                    cinfo.primary_flypy = cinfo.all_readings[0].second;
                }

                if (!cinfo.primary_pinyin.empty()) {
                    if (!exp.summary_pinyin.empty()) exp.summary_pinyin.push_back('\'');
                    exp.summary_pinyin.append(cinfo.primary_pinyin);
                    if (!exp.summary_flypy.empty()) exp.summary_flypy.push_back('\'');
                    exp.summary_flypy.append(cinfo.primary_flypy);
                    exp.summary_abbrev.push_back(cinfo.primary_flypy[0]);
                }
                exp.char_breakdown.push_back(std::move(cinfo));
            }
            idx += matched_len;
        } else {
            // Non-CJK / unknown symbol
            CharacterQueryInfo cinfo;
            cinfo.character = char_strs[idx];
            exp.char_breakdown.push_back(std::move(cinfo));
            ++idx;
        }
    }
    return exp;
}

} // namespace flypy
