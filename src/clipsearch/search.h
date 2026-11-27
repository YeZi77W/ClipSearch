#pragma once

#include <drogon/HttpTypes.h>
#include <json/json.h>
#include <stdexcept>
#include <string_view>

namespace clipsearch {

inline constexpr std::size_t maxTextSearchBody = 4 * 1024;
inline constexpr std::size_t maxImageSearchBody = 5 * 1024 * 1024;
inline constexpr std::size_t maxInternalSearchBody = 8 * 1024 * 1024;
inline constexpr unsigned int maxSearchResults = 12;
inline constexpr unsigned int maxFrameCount = 2048;

class SearchInputError : public std::runtime_error {
public:
    SearchInputError(drogon::HttpStatusCode status, const char* message)
        : std::runtime_error(message), status(status) {}
    const drogon::HttpStatusCode status;
};

Json::Value textQuery(std::string_view body);
Json::Value imageQuery(std::string_view body, drogon::ContentType type);

}  // namespace clipsearch
