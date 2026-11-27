#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace clipsearch {

class UnsupportedMedia : public std::runtime_error {
public:
    UnsupportedMedia() : std::runtime_error("需要有时长的 H.264 MP4，音轨须为 AAC 或无音轨") {}
};

std::uint64_t probeMp4(const std::string& path);

struct ByteRange {
    enum class Kind { full, partial, invalid };
    Kind kind;
    std::size_t first;
    std::size_t last;
};

ByteRange selectRange(std::string_view header, bool ifRangeMatches, std::size_t size);

}  // namespace clipsearch
