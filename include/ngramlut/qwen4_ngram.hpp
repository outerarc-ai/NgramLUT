#pragma once

#include "ngramlut/types.hpp"

#include <cstdint>
#include <vector>

namespace ngramlut {

struct QwenNGramConfig {
    std::uint64_t vocab_size{248320};
    std::uint64_t ngram_vocab_size_base{10000000};
    std::uint32_t ngram_size{3};
    std::uint32_t heads_per_ngram{8};
    std::uint32_t ple_layer_index{0};
    std::int64_t seed{0};
    std::int64_t eos_token_id{248044};
};

struct QwenNGramLayout {
    std::vector<std::uint64_t> head_vocab_sizes;
    std::vector<std::uint64_t> head_offsets;
    std::vector<std::uint64_t> multipliers;
    std::uint64_t total_vocab_size{0};
    std::uint32_t heads_per_ngram{0};
    std::uint32_t ngram_size{0};
};

class QwenNGramHasher {
public:
    explicit QwenNGramHasher(QwenNGramConfig config);

    [[nodiscard]] std::size_t heads_per_token() const {
        return layout_.head_vocab_sizes.size();
    }

    [[nodiscard]] const QwenNGramLayout& layout() const noexcept { return layout_; }

    // Returns heads in n-gram order: all bigram heads, then trigram heads.
    [[nodiscard]] std::vector<RowId> hash_sequence(
        const std::vector<std::int64_t>& token_ids) const;

    // Previous tokens are ordered newest-last and may contain EOS-padded context.
    // For a 3-gram model, pass at most the two tokens preceding current_token.
    [[nodiscard]] std::vector<RowId> hash_next(
        const std::vector<std::int64_t>& previous_tokens,
        std::int64_t current_token) const;

private:
    QwenNGramConfig config_;
    QwenNGramLayout layout_;
};

}  // namespace ngramlut
