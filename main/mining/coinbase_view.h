#pragma once
// Read-only, bounded decoder for the *display* of a Stratum coinbase transaction.
// It never alters hashing, job construction, extranonces or share submission.
#include <stddef.h>
#include <stdint.h>

namespace coinbase_view {
constexpr uint64_t MAX_MONEY_SATS = 21000000ULL * 100000000ULL;
// A display guard, not a consensus limit. An extraordinary block is shown as
// 'unavailable' rather than a misleading or corrupt multi-billion-coin value.
constexpr uint64_t MAX_DISPLAY_SATS = 1000ULL * 100000000ULL;

struct Parsed {
    size_t script_start = 0;
    size_t script_len = 0;
    size_t outputs_start = 0;  // immediately AFTER the varint output count
    uint64_t output_count = 0;
    uint64_t reward_sats = 0;
};

inline bool skip(size_t len, size_t &offset, uint64_t n)
{
    if (offset > len || n > len - offset) return false;
    offset += static_cast<size_t>(n);
    return true;
}

inline bool varint(const uint8_t *bytes, size_t len, size_t &offset, uint64_t &out)
{
    if (!bytes || offset >= len) return false;
    uint8_t prefix = bytes[offset++];
    if (prefix < 0xfd) { out = prefix; return true; }
    const size_t n = prefix == 0xfd ? 2 : prefix == 0xfe ? 4 : 8;
    if (n > len - offset) return false;
    uint64_t value = 0;
    for (size_t i = 0; i < n; ++i) value |= uint64_t(bytes[offset++]) << (8 * i);
    if ((prefix == 0xfd && value < 0xfd) ||
        (prefix == 0xfe && value <= 0xffff) ||
        (prefix == 0xff && value <= 0xffffffffULL)) return false;
    out = value;
    return true;
}

inline bool inspect(const uint8_t *bytes, size_t len, Parsed &result)
{
    result = Parsed{};
    if (!bytes || len < 4 + 1 + 36 + 1 + 4 + 1 + 8 + 1 + 4) return false;
    size_t o = 4; // transaction version
    bool witness = false;
    if (o + 1 < len && bytes[o] == 0 && bytes[o + 1] == 1) {
        witness = true;
        o += 2;
    }
    uint64_t inputs = 0;
    if (!varint(bytes, len, o, inputs) || inputs != 1) return false;
    // Stratum mining.notify describes a coinbase with exactly one input.
    if (!skip(len, o, 36)) return false; // previous transaction and output index
    uint64_t sig_len = 0;
    if (!varint(bytes, len, o, sig_len) || sig_len < 2 || sig_len > 100 ||
        !skip(len, o, sig_len + 4)) return false; // scriptSig and sequence
    result.script_start = o - static_cast<size_t>(sig_len) - 4;
    result.script_len = static_cast<size_t>(sig_len);

    if (!varint(bytes, len, o, result.output_count) || !result.output_count ||
        result.output_count > (len - o) / 9) return false;
    result.outputs_start = o;
    uint64_t sum = 0;
    for (uint64_t i = 0; i < result.output_count; ++i) {
        if (o > len || len - o < 8) return false;
        uint64_t sats = 0;
        for (int j = 0; j < 8; ++j) sats |= uint64_t(bytes[o++]) << (8 * j);
        if (sats > MAX_MONEY_SATS || sum > MAX_MONEY_SATS - sats) return false;
        sum += sats;
        uint64_t script_len = 0;
        if (!varint(bytes, len, o, script_len) || !skip(len, o, script_len)) return false;
    }
    if (witness) {
        for (uint64_t i = 0; i < inputs; ++i) {
            uint64_t items = 0;
            if (!varint(bytes, len, o, items) || items > len - o) return false;
            for (uint64_t j = 0; j < items; ++j) {
                uint64_t item_len = 0;
                if (!varint(bytes, len, o, item_len) || !skip(len, o, item_len)) return false;
            }
        }
    }
    // Require the complete locktime, with no trailing bytes mistaken for outputs.
    if (o > len || len - o != 4 || sum == 0 || sum > MAX_DISPLAY_SATS) return false;
    result.reward_sats = sum;
    return true;
}
} // namespace coinbase_view
