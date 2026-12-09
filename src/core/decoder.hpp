#pragma once

#include "core/dictionary.hpp"
#include "core/shuangpin.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace flypy {

enum class CandidateKind : std::uint8_t {
    Sentence = 0,
    ExactWord = 1,
    AbbrevWord = 2,
    PrefixWord = 3,
    SingleChar = 4,
};

struct Candidate {
    std::string text;
    std::size_t consumed_raw_len = 0; // Bytes consumed in the decoded `sub_code`
    std::uint32_t last_vocab_id = kInvalidWordId;
    float last_backoff = 0.0f;
    float score = -100.0f;
    CandidateKind kind = CandidateKind::SingleChar;
    bool from_user_dict = false;
};

struct DecodeContext {
    std::uint32_t prev_vocab_id = kInvalidWordId;
    float prev_backoff = 0.0f;
    bool enable_abbrev = true;
    std::size_t max_candidates = 512; // Generous default; single-char queries keep all characters reachable
};

struct CharacterQueryInfo {
    std::string character;
    std::string primary_pinyin;
    std::string primary_flypy;
    std::vector<std::pair<std::string, std::string>> all_readings; // (pinyin, 2-key flypy)
};

struct QueryExplanation {
    std::string input;
    std::string summary_pinyin;
    std::string summary_flypy;
    std::string summary_abbrev;
    std::string summary_mnemonic;
    std::vector<CharacterQueryInfo> char_breakdown;
    std::vector<Candidate> decoded_candidates;
};

class BigramBeamDecoder {
public:
    static constexpr std::size_t kBeamWidth = 6;
    static constexpr std::size_t kMaxSpanSyllables = 8;

    BigramBeamDecoder(const SystemDictionary& sys_dict, const UserDictionary* user_dict = nullptr) noexcept
        : sys_dict_(sys_dict), user_dict_(user_dict) {}

    void set_user_dictionary(const UserDictionary* user_dict) noexcept {
        user_dict_ = user_dict;
    }

    // Decodes unconsumed shuangpin `sub_code` into ranked Candidates.
    [[nodiscard]] std::vector<Candidate>
    decode(std::string_view sub_code, const DecodeContext& ctx = {}) const;

    // Reverse / forward query helper for `flypy query <Chinese | Pinyin | Shuangpin>`
    [[nodiscard]] QueryExplanation
    explain_query(std::string_view query) const;

private:
    const SystemDictionary& sys_dict_;
    const UserDictionary* user_dict_ = nullptr;
};

} // namespace flypy
