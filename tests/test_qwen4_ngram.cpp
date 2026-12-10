#include "ngramlut/qwen4_ngram.hpp"

#include <iostream>
#include <string>
#include <vector>

using namespace ngramlut;

namespace {

int failures = 0;

void expect_rows(const std::vector<RowId>& actual,
                 const std::vector<RowId>& expected,
                 const std::string& name) {
    if (actual != expected) {
        std::cerr << "FAIL: " << name << "\nactual:";
        for (auto row : actual) std::cerr << ' ' << row;
        std::cerr << "\nexpected:";
        for (auto row : expected) std::cerr << ' ' << row;
        std::cerr << '\n';
        ++failures;
    } else {
        std::cout << "PASS: " << name << '\n';
    }
}

}  // namespace

int main() {
    QwenNGramConfig config;
    config.vocab_size = 248320;
    config.ngram_vocab_size_base = 20;
    config.heads_per_ngram = 2;
    config.seed = 123;
    config.eos_token_id = 248044;
    QwenNGramHasher hasher(config);

    if (hasher.layout().head_vocab_sizes != std::vector<std::uint64_t>{23, 29, 31, 37}) {
        std::cerr << "FAIL: prime sizes\n";
        ++failures;
    }
    if (hasher.layout().head_offsets != std::vector<std::uint64_t>{0, 23, 52, 83}) {
        std::cerr << "FAIL: head offsets\n";
        ++failures;
    }
    if (hasher.layout().multipliers !=
        std::vector<std::uint64_t>{34128864331321ULL, 11465624978961ULL, 1939694834367ULL}) {
        std::cerr << "FAIL: SplitMix multipliers\n";
        ++failures;
    }

    expect_rows(hasher.hash_sequence({248000, 248111, 17, 248222, 999}),
                {1, 39, 66, 118, 13, 38, 78, 115, 0, 30, 64, 116,
                 17, 47, 68, 99, 9, 23, 56, 119},
                "overflow-sensitive real-token IDs");

    expect_rows(hasher.hash_sequence({10, 20, 248044, 248001, 248002}),
                {9, 37, 62, 89, 11, 26, 62, 84, 2, 29, 75, 101,
                 3, 46, 81, 119, 15, 46, 65, 104},
                "EOS resets preceding context");

    const auto full = hasher.hash_sequence({248000, 248111, 17, 248222, 999});
    const auto next = hasher.hash_next({248222, 999}, 12345);
    const auto with_next = hasher.hash_sequence({248000, 248111, 17, 248222, 999, 12345});
    expect_rows(next, std::vector<RowId>(with_next.end() - 4, with_next.end()),
                "decode hash_next matches final prefill position");

    if (full.size() != 20) {
        std::cerr << "FAIL: five positions produce twenty head rows\n";
        ++failures;
    }

    config.ple_layer_index = 1;
    QwenNGramHasher second_ple(config);
    if (second_ple.layout().head_vocab_sizes !=
        std::vector<std::uint64_t>{41, 43, 47, 53}) {
        std::cerr << "FAIL: later PLE layers continue global prime numbering\n";
        ++failures;
    }

    bool rejected = false;
    try {
        (void)hasher.hash_sequence({-1});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    if (!rejected) {
        std::cerr << "FAIL: negative token IDs are rejected\n";
        ++failures;
    }

    return failures == 0 ? 0 : 1;
}
