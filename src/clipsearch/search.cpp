#include "search.h"

#include <drogon/utils/Utilities.h>
#include <cstdint>
#include <memory>

namespace clipsearch {
namespace {

bool space(std::uint32_t c) {
    return (c >= 9 && c <= 13) || (c >= 0x1c && c <= 0x20) ||
        c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
        c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

std::uint32_t codePoint(std::string_view text, std::size_t& position) {
    const auto lead = static_cast<unsigned char>(text[position++]);
    if (lead < 0x80) return lead;
    auto invalid = [] { return SearchInputError(drogon::k400BadRequest, "搜索文字必须是有效的 Unicode"); };
    if (lead < 0xc2 || lead > 0xf4) throw invalid();
    const unsigned int width = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    std::uint32_t c = lead & (0x7f >> width);
    if (text.size() - position < width - 1) throw invalid();
    for (unsigned int i = 1; i < width; ++i) {
        const auto next = static_cast<unsigned char>(text[position++]);
        if ((next & 0xc0) != 0x80) throw invalid();
        c = (c << 6) | (next & 0x3f);
    }
    if ((width == 3 && c < 0x800) || (width == 4 && c < 0x10000) ||
        (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) throw invalid();
    return c;
}

std::string trimQuery(std::string_view query) {
    std::size_t first = query.size(), last = 0, count = 0, length = 0;
    for (std::size_t pos = 0; pos < query.size();) {
        const auto start = pos;
        const auto c = codePoint(query, pos);
        const bool whitespace = space(c);
        if (first == query.size() && whitespace) continue;
        ++count;
        if (!whitespace) {
            if (first == query.size()) first = start;
            last = pos;
            length = count;
        }
    }
    if (length == 0) throw SearchInputError(drogon::k400BadRequest, "请输入搜索文字");
    if (length > 200)
        throw SearchInputError(drogon::k413RequestEntityTooLarge, "搜索文字最多 200 个字符");
    return std::string(query.substr(first, last - first));
}

}  // namespace

Json::Value textQuery(std::string_view body) {
    if (body.empty()) throw SearchInputError(drogon::k400BadRequest, "请输入搜索文字");
    Json::CharReaderBuilder builder;
    builder["allowComments"] = false;
    builder["failIfExtra"] = true;
    builder["rejectDupKeys"] = true;
    auto reader = std::unique_ptr<Json::CharReader>(builder.newCharReader());
    Json::Value input;
    std::string errors;
    if (!reader->parse(body.data(), body.data() + body.size(), &input, &errors) ||
        !input.isObject() || !input["query"].isString())
        throw SearchInputError(drogon::k400BadRequest, "搜索请求需要 JSON 文字字段 query");
    Json::Value query(Json::objectValue);
    query["modality"] = "text";
    query["query"] = trimQuery(input["query"].asString());
    return query;
}

Json::Value imageQuery(std::string_view body, drogon::ContentType type) {
    const bool jpeg = body.substr(0, 2) == "\xff\xd8";
    const bool png = body.substr(0, 8) == "\x89PNG\r\n\x1a\n";
    if (!jpeg && !png)
        throw SearchInputError(drogon::k400BadRequest, "无法读取 JPEG 或 PNG 图片");
    if ((jpeg && type != drogon::CT_IMAGE_JPG) || (png && type != drogon::CT_IMAGE_PNG))
        throw SearchInputError(drogon::k415UnsupportedMediaType, "图片内容与声明的类型不匹配");
    Json::Value query(Json::objectValue);
    query["modality"] = "image";
    query["image_base64"] = drogon::utils::base64Encode(body);
    return query;
}

}  // namespace clipsearch
