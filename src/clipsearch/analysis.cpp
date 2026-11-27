#include "analysis.h"
#include "search.h"

#include <drogon/HttpClient.h>
#include <trantor/net/EventLoopThread.h>
#include "01_types.h"
#include "07_client.h"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>

namespace clipsearch {
namespace {

bool validId(const std::string& id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

constexpr std::string_view scratchPrefix = "clipsearch-task-";

class Scratch {
public:
    explicit Scratch(const std::filesystem::path& root)
        : path_((root / (std::string(scratchPrefix) + "XXXXXX")).string()) {
        if (!mkdtemp(path_.data())) throw std::runtime_error("could not make analysis scratch directory");
    }
    ~Scratch() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
        if (error) LOG_ERROR << "ClipSearch analysis scratch cleanup: " << error.message();
    }
    std::filesystem::path file() const { return std::filesystem::path(path_) / "source.mp4"; }

private:
    std::string path_;
};

void clearInterruptedScratch(const std::filesystem::path& directory) {
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const auto name = entry.path().filename().string();
        if (name.compare(0, scratchPrefix.size(), scratchPrefix) != 0 ||
            name.size() != scratchPrefix.size() + 6 || !entry.is_directory() || entry.is_symlink())
            continue;
        std::error_code error;
        std::filesystem::remove_all(entry.path(), error);
        if (error) LOG_ERROR << "ClipSearch startup scratch cleanup: " << error.message();
    }
}

}  // namespace

struct Analysis::Impl {
    explicit Impl(const Config& config)
        : settings(config.ai.value()), mysql(config.mysql), appid(config.appid), userid(config.userid) {
        auto interrupted = std::async(std::launch::async, [this] {
            return Database(mysql).recoverInterruptedAnalysis();
        }).get();
        clearInterruptedScratch(settings.scratchDir);
        loop.run();
        active = !interrupted.empty();
        worker = std::thread([this, interrupted = std::move(interrupted)] {
            for (const auto& id : interrupted) revoke(id);
            run();
        });
    }

    ~Impl() {
        close();
        worker.join();
    }

    drogon::HttpResponsePtr videoRequest(drogon::HttpMethod method, const std::string& id,
                                         const std::string& endpoint, double timeout,
                                         std::string body = {}) {
        if (!validId(id)) throw std::runtime_error("invalid analysis video ID");
        return request(method, "/internal/videos/" + id + endpoint, timeout, std::move(body),
                       drogon::CT_VIDEO_MP4);
    }

    drogon::HttpResponsePtr request(drogon::HttpMethod method, const std::string& path,
                                    double timeout, std::string body = {},
                                    drogon::ContentType type = drogon::CT_NONE) {
        auto request = drogon::HttpRequest::newHttpRequest();
        request->setMethod(method);
        request->setPath(path);
        request->addHeader("Authorization", "Bearer " + settings.token);
        if (method == drogon::Post) {
            request->setContentTypeCode(type);
            request->setBody(std::move(body));
        }
        // Separate connections allow DELETE and cover to finish while POST is encoding.
        auto client = drogon::HttpClient::newHttpClient(settings.baseUrl, loop.getLoop());
        const auto [result, response] = client->sendRequest(request, timeout);
        if (result != drogon::ReqResult::Ok || !response)
            throw std::runtime_error("AI HTTP transport result " + std::to_string(static_cast<int>(result)));
        return response;
    }

    void revoke(const std::string& id) noexcept {
        try {
            const auto response = videoRequest(drogon::Delete, id, "/analysis", 3);
            if (response->statusCode() != drogon::k204NoContent)
                throw std::runtime_error("AI delete HTTP " + std::to_string(response->statusCode()));
        } catch (const std::exception& failure) {
            LOG_WARN << "ClipSearch analysis id=" << id << " stage=revoke: " << failure.what();
        }
    }

    bool enqueue(const std::string& id) {
        {
            std::lock_guard lock(mutex);
            if (closed || pending.size() >= 8) return false;
            pending.push_back(id);
        }
        ready.notify_one();
        return true;
    }

    void close() {
        {
            std::lock_guard lock(mutex);
            closed = true;
        }
        ready.notify_all();
    }

    bool idle() const {
        std::lock_guard lock(mutex);
        return pending.empty() && !active;
    }

    void run() {
        for (;;) {
            std::string id;
            bool stopping = false;
            {
                std::unique_lock lock(mutex);
                active = false;
                ready.wait(lock, [&] { return closed || !pending.empty(); });
                if (pending.empty()) return;
                active = true;
                id = std::move(pending.front());
                pending.pop_front();
                stopping = closed;
            }
            if (stopping) {
                finish(id, false, false);
            } else {
                analyze(id);
            }
        }
    }

    void finish(const std::string& id, bool success, bool sent) {
        try {
            Database database(mysql);
            if (database.finishAnalysis(id, success ? "completed" : "failed")) {
                if (success || !sent) return;
            } else {
                const auto row = database.find(id, true);
                if (!row.isNull() && row["analysis_status"].asString() != "failed") return;
            }
        } catch (const std::exception& failure) {
            LOG_ERROR << "ClipSearch analysis id=" << id << " stage=write_status: " << failure.what();
            return;  // SQL outcome is uncertain. Leave AI artifacts for reconciliation.
        }
        if (sent) revoke(id);
    }

    void analyze(const std::string& id) {
        const char* stage = "check_status";
        bool sent = false;
        bool success = false;
        try {
            const auto row = Database(mysql).find(id, true);
            if (row.isNull() || row["analysis_status"].asString() != "analyzing") return;
            const auto expected = row["size_bytes"].asUInt64();
            if (!expected || expected > maxVideoBytes) throw std::runtime_error("invalid original size");
            stage = "storage_download";
            Scratch scratch(settings.scratchDir);
            const auto path = scratch.file().string();
            client_c sdk;
            if (sdk.download_to_file(appid.c_str(), userid.c_str(), id.c_str(), path.c_str()) != OK)
                throw std::runtime_error("SDK download failed");
            if (std::filesystem::file_size(path) != expected)
                throw std::runtime_error("download size differs from business metadata");
            std::ifstream file(path, std::ios::binary);
            std::string body(static_cast<std::size_t>(expected), '\0');
            if (!file.read(body.data(), static_cast<std::streamsize>(body.size())))
                throw std::runtime_error("could not read downloaded video");

            stage = "recheck_status";
            const auto current = Database(mysql).find(id, true);
            if (current.isNull() || current["analysis_status"].asString() != "analyzing") return;
            stage = "ai_request";
            sent = true;
            const auto response = videoRequest(drogon::Post, id, "/analysis", settings.timeoutSec,
                                               std::move(body));
            if (response->statusCode() != drogon::k200OK)
                throw std::runtime_error("AI analysis HTTP " + std::to_string(response->statusCode()));
            const auto data = response->getJsonObject();
            if (!data || !data->isObject() || !(*data)["video_id"].isString() ||
                (*data)["video_id"].asString() != id || !(*data)["frame_count"].isUInt() ||
                (*data)["frame_count"].asUInt() == 0 || !(*data)["embedding_dim"].isUInt() ||
                (*data)["embedding_dim"].asUInt() == 0)
                throw std::runtime_error("invalid AI analysis response");
            success = true;
        } catch (const std::exception& failure) {
            LOG_WARN << "ClipSearch analysis id=" << id << " stage=" << stage << ": " << failure.what();
        }
        finish(id, success, sent);
    }

    const AiConfig settings;
    const MysqlConfig mysql;
    const std::string appid;
    const std::string userid;
    trantor::EventLoopThread loop;
    mutable std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::string> pending;
    bool closed = false;
    bool active = false;
    std::thread worker;
};

Analysis::Analysis(const Config& config) : impl_(std::make_unique<Impl>(config)) {}
Analysis::~Analysis() = default;
bool Analysis::enqueue(const std::string& id) { return impl_->enqueue(id); }
void Analysis::revoke(const std::string& id) noexcept { impl_->revoke(id); }
drogon::HttpResponsePtr Analysis::cover(const std::string& id) {
    return impl_->videoRequest(drogon::Get, id, "/cover", 5);
}
drogon::HttpResponsePtr Analysis::frame(const std::string& id, unsigned int index) {
    return impl_->videoRequest(drogon::Get, id, "/frames/" + std::to_string(index), 5);
}
drogon::HttpResponsePtr Analysis::search(const Json::Value& query) {
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    writer["emitUTF8"] = true;
    auto body = Json::writeString(writer, query);
    if (body.size() > maxInternalSearchBody)
        throw std::runtime_error("AI candidate search body exceeds 8 MiB");
    return impl_->request(drogon::Post, "/internal/search",
                          std::min(30u, impl_->settings.timeoutSec), std::move(body),
                          drogon::CT_APPLICATION_JSON);
}
void Analysis::close() { impl_->close(); }
bool Analysis::idle() const { return impl_->idle(); }

}  // namespace clipsearch
