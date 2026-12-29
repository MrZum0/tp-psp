#pragma once

#include <cstdint>
#include <string>
#include <dolphin/dvd.h>

namespace dusk::iso {

enum class ValidationError : uint8_t {
    Success = 0,
    FileNotFound,
    InvalidFormat,
    UnsupportedRegion,
    Unknown,
};

struct DiscInfo {
    char gameId[7] = "GZ2E01";
    uint8_t revision = 0;
    bool isWii = false;
    bool isPal = false;
    bool isJpn = false;
    bool isUsa = true;
};

inline ValidationError inspect(const char*, DiscInfo& out) {
    out = DiscInfo{};
    return ValidationError::Success;
}

} // namespace dusk::iso
