#pragma once

#include "videos.h"

namespace clipsearch {

class Analysis {
public:
    explicit Analysis(const Config& config);
    ~Analysis();
    bool enqueue(const std::string& id);
    void revoke(const std::string& id) noexcept;
    drogon::HttpResponsePtr cover(const std::string& id);
    drogon::HttpResponsePtr frame(const std::string& id, unsigned int index);
    drogon::HttpResponsePtr search(const Json::Value& query);
    void close();
    bool idle() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace clipsearch
