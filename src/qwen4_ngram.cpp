#include "ngramlut/qwen4_ngram.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace ngramlut {
namespace {

constexpr std::uint64_t kMask64 = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kSplitMixGamma = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t kSplitMixM1 = 0xBF58476D1CE4E5B9ULL;
constexpr std::uint64_t kSplitMixM2 = 0x94D049BB133111EBULL;
constexpr std::int64_t kPrime1 = 10007;

std::uint64_t splitmix64(std::uint64_t value) {
    value += kSplitMixGamma;
    value = (value ^ (value >> 30U)) * kSplitMixM1;
    value = (value ^ (value >> 27U)) * kSplitMixM2;
    return value ^ (value >> 31U);
}

bool is_prime(std::uint64_t value) {
    if (value < 2) {
        return false;
    }
    if (value % 2 == 0) {
        return value == 2;
    }
    for (std::uint64_t divisor = 3; divisor <= value / divisor; divisor += 2) {
        if (value % divisor == 0) {
            return false;
        }
    }
    return true;
}

std::uint64_t nth_prime_after(std::uint64_t start, std::uint32_t count) {
    auto prime = start;
    for (std::uint32_t i = 0; i < count; ++i) {
        ++prime;
        while (!is_prime(prime)) {
            ++prime;
        }
    }
    return prime;
}

}  // namespace

QwenNGramHasher::QwenNGramHasher(QwenNGramConfig config) : config_(config) {
    if (config_.ngram_size < 2 || config_.heads_per_ngram == 0 ||
        config_.vocab_size == 0 || config_.ngram_vocab_size_base < 2 ||
        config_.eos_token_id < 0 ||
        static_cast<std::uint64_t>(config_.eos_token_id) >= config_.vocab_size) {
        throw std::invalid_argument("invalid Qwen n-gram configuration");
    }

    const auto ngram_heads = (config_.ngram_size - 1) * config_.heads_per_ngram;
    layout_.heads_per_ngram = config_.heads_per_ngram;
    layout_.ngram_size = config_.ngram_size;
    layout_.head_vocab_sizes.reserve(ngram_heads);
    layout_.head_offsets.reserve(ngram_heads);

    std::uint64_t offset = 0;
    for (std::uint32_t head = 0; head < ngram_heads; ++head) {
        const auto global_head = config_.ple_layer_index * ngram_heads + head;
        const auto size = nth_prime_after(config_.ngram_vocab_size_base - 1,
                                          global_head + 1);
        layout_.head_vocab_sizes.push_back(size);
        layout_.head_offsets.push_back(offset);
        offset += size;
    }
    layout_.total_vocab_size = offset;

    const auto max_long = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    const auto multiplier_max = max_long / config_.vocab_size;
    const auto half_bound = std::max<std::uint64_t>(1, multiplier_max / 2);
    const auto base_seed = static_cast<std::uint64_t>(config_.seed) +
                           static_cast<std::uint64_t>(kPrime1) * config_.ple_layer_index;

    for (std::uint32_t index = 0; index < config_.ngram_size; ++index) {
        const auto value = base_seed + kSplitMixGamma * (index + 1);
        layout_.multipliers.push_back(2 * (splitmix64(value) % half_bound) + 1);
    }
}

std::vector<RowId> QwenNGramHasher::hash_sequence(
    const std::vector<std::int64_t>& token_ids) const {
    const auto context_len = config_.ngram_size - 1;
    std::vector<std::int64_t> history(context_len, config_.eos_token_id);
    history.insert(history.end(), token_ids.begin(), token_ids.end());

    std::vector<RowId> result;
    result.reserve(token_ids.size() * heads_per_token());

    for (const auto token : token_ids) {
        if (token < 0 || static_cast<std::uint64_t>(token) >= config_.vocab_size) {
            throw std::invalid_argument("token ID is outside the configured vocabulary");
        }
    }

    for (std::size_t position = context_len; position < history.size(); ++position) {
        std::vector<std::int64_t> shifted(config_.ngram_size, config_.eos_token_id);
        for (std::uint32_t shift = 0; shift < config_.ngram_size; ++shift) {
            if (shift > 0) {
                const auto previous_position = position - shift;
                bool valid = true;
                for (std::uint32_t back = 1; back <= shift; ++back) {
                    if (history[position - back] == config_.eos_token_id) {
                        valid = false;
                        break;
                    }
                }
                if (valid) {
                    shifted[shift] = history[previous_position];
                }
            } else {
                shifted[shift] = history[position];
            }
        }

        for (std::uint32_t ngram = 2; ngram <= config_.ngram_size; ++ngram) {
            // PyTorch int64 arithmetic wraps on overflow, and torch.remainder
            // returns a non-negative result for a positive divisor.
            std::uint64_t mixed_bits = static_cast<std::uint64_t>(shifted[0]) *
                                       layout_.multipliers[0];
            for (std::uint32_t p = 1; p < ngram; ++p) {
                mixed_bits ^= static_cast<std::uint64_t>(shifted[p]) *
                              layout_.multipliers[p];
            }
            const auto mixed = std::bit_cast<std::int64_t>(mixed_bits);
            const auto first_head = (ngram - 2) * config_.heads_per_ngram;
            for (std::uint32_t h = 0; h < config_.heads_per_ngram; ++h) {
                const auto head = first_head + h;
                const auto modulus = static_cast<std::int64_t>(
                    layout_.head_vocab_sizes[head]);
                std::int64_t remainder = mixed % modulus;
                if (remainder < 0) {
                    remainder += modulus;
                }
                result.push_back(static_cast<RowId>(remainder) +
                                 layout_.head_offsets[head]);
            }
        }
    }
    return result;
}

std::vector<RowId> QwenNGramHasher::hash_next(
    const std::vector<std::int64_t>& previous_tokens,
    std::int64_t current_token) const {
    if (previous_tokens.size() > config_.ngram_size - 1) {
        throw std::invalid_argument("too much n-gram context");
    }
    std::vector<std::int64_t> history(config_.ngram_size - 1 - previous_tokens.size(),
                                      config_.eos_token_id);
    history.insert(history.end(), previous_tokens.begin(), previous_tokens.end());
    history.push_back(current_token);
    auto rows = hash_sequence(history);
    const auto count = heads_per_token();
    if (rows.size() < count) {
        throw std::logic_error("short n-gram hash result");
    }
    return std::vector<RowId>(rows.end() - static_cast<std::ptrdiff_t>(count), rows.end());
}

}  // namespace ngramlut
