#pragma once

#include <chrono>
#include <string>

// Upper bound for `--timeout SECONDS`: one day. Besides being a sane ceiling
// for a restore timeout, keeping it far below LLONG_MAX / 1e9 also guarantees
// steady_clock::now() + timeout can never overflow a nanosecond tick count.
inline constexpr unsigned long long kMaxRestoreTimeoutSeconds = 86400;

inline bool parse_positive_seconds(const std::string& s, std::chrono::milliseconds& out) {
    if (s.empty()) return false;
    unsigned long long value = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const unsigned long long digit = static_cast<unsigned long long>(c - '0');
        if (value > (kMaxRestoreTimeoutSeconds - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (value == 0) return false;
    out = std::chrono::milliseconds(static_cast<long long>(value) * 1000);
    return true;
}
