#include "videos.h"
#include "media.h"
#include "analysis.h"
#include "search.h"

#include <drogon/RequestStream.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <unistd.h>
#include "01_types.h"
#include "07_client.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

namespace clipsearch {
namespace {

using namespace drogon;
using Reply = std::function<void(const HttpResponsePtr&)>;
using Job = std::function<HttpResponsePtr()>;

HttpResponsePtr json(Json::Value value, HttpStatusCode status = k200OK) {
    auto response = HttpResponse::newHttpJsonResponse(std::move(value));
    response->setStatusCode(status);
    response->addHeader("Cache-Control", "no-store");
    return response;
}

HttpResponsePtr error(HttpStatusCode status, const char* message) {
    Json::Value value(Json::objectValue);
    value["message"] = message;
    return json(std::move(value), status);
}

HttpResponsePtr missing() { return error(k404NotFound, "视频不存在"); }
HttpResponsePtr busy() { return error(k503ServiceUnavailable, "服务繁忙，请稍后重试"); }
HttpResponsePtr tooLarge() { return error(k413RequestEntityTooLarge, "上传文件或表单超出限制"); }
HttpResponsePtr badForm() { return error(k400BadRequest, "请上传一个名为 file 的非空文件"); }
HttpResponsePtr unavailable() { return error(k503ServiceUnavailable, "视频服务暂时不可用"); }
HttpResponsePtr cleanupPending() {
    return error(k503ServiceUnavailable, "视频已隐藏，存储清理未确认");
}

class Workers {
public:
    Workers(std::size_t count, std::size_t capacity) : capacity_(capacity) {
        try {
            for (std::size_t i = 0; i < count; ++i)
                threads_.emplace_back([this] { run(); });
        } catch (...) {
            stop();
            throw;
        }
    }
    ~Workers() { stop(); }

    bool submit(std::function<void()> task) {
        {
            std::lock_guard lock(mutex_);
            if (closed_ || outstanding_ >= capacity_) return false;
            tasks_.push_back(std::move(task));
            ++outstanding_;
        }
        ready_.notify_one();
        return true;
    }
    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        ready_.notify_all();
    }
    bool idle() const {
        std::lock_guard lock(mutex_);
        return outstanding_ == 0;
    }

private:
    void stop() {
        close();
        for (auto& thread : threads_) thread.join();
    }
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [&] { return closed_ || !tasks_.empty(); });
                if (tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            try {
                task();
            } catch (const std::exception& failure) {
                LOG_ERROR << "ClipSearch worker: " << failure.what();
            }
            std::lock_guard lock(mutex_);
            --outstanding_;
        }
    }
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::function<void()>> tasks_;
    std::vector<std::thread> threads_;
    std::size_t outstanding_ = 0;
    bool closed_ = false;
};

HttpResponsePtr execute(const char* stage, const std::string& id, const Job& job) {
    try {
        return job();
    } catch (const UnsupportedMedia& failure) {
        return error(k415UnsupportedMediaType, failure.what());
    } catch (const std::exception& failure) {
        LOG_ERROR << "ClipSearch " << stage << " id=" << id << ": " << failure.what();
        return unavailable();
    }
}

class StagedFile {
public:
    explicit StagedFile(const std::filesystem::path& directory)
        : path_((directory / "clipsearch-XXXXXX").string()) {
        fd_ = mkostemp(path_.data(), O_CLOEXEC);
        if (fd_ < 0) throw std::runtime_error("could not create upload staging file");
    }
    ~StagedFile() {
        if (fd_ >= 0) close(fd_);
        if (unlink(path_.c_str()) != 0) LOG_ERROR << "could not remove staging file " << path_;
    }
    void append(std::string_view chunk) {
        while (!chunk.empty()) {
            const auto written = write(fd_, chunk.data(), chunk.size());
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw std::runtime_error("upload staging write failed");
            chunk.remove_prefix(static_cast<std::size_t>(written));
        }
    }
    const std::string& finish() {
        const int fd = fd_;
        fd_ = -1;
        if (close(fd) != 0) throw std::runtime_error("upload staging close failed");
        return path_;
    }

private:
    std::string path_;
    int fd_;
};

// Each admitted request has its own bounded handoff from HTTP I/O to a staging worker.
class Upload {
public:
    explicit Upload(Reply reply) : reply_(std::move(reply)) {}

    bool append(std::string_view bytes) {
        constexpr std::size_t maxQueued = 2 * 1024 * 1024;
        std::lock_guard lock(mutex_);
        if (done_) return false;
        if (bytes.size() > maxQueued - queuedBytes_) {
            failLocked(busy());
            return false;
        }
        queuedBytes_ += bytes.size();
        if (!chunks_.empty() && chunks_.back().size() + bytes.size() <= maxMemoryBody)
            chunks_.back().append(bytes.data(), bytes.size());
        else
            chunks_.emplace_back(bytes);
        ready_.notify_one();
        return true;
    }

    void finish(HttpResponsePtr failure = {}) {
        std::lock_guard lock(mutex_);
        if (done_) return;
        if (failure) failLocked(std::move(failure));
        else {
            done_ = true;
            ready_.notify_one();
        }
    }

    template<class Publish>
    HttpResponsePtr stage(const std::filesystem::path& directory,
                          const std::atomic<bool>& accepting, Publish publish) {
        StagedFile file(directory);
        using Clock = std::chrono::steady_clock;
        const auto timeout = Clock::now() + std::chrono::minutes(2);
        for (;;) {
            std::unique_lock lock(mutex_);
            ready_.wait_for(lock, std::chrono::milliseconds(100),
                            [&] { return done_ || !chunks_.empty(); });
            if (failure_) return failure_;
            if (!accepting || Clock::now() >= timeout) {
                failLocked(busy());
                return failure_;
            }
            if (!chunks_.empty()) {
                auto chunk = std::move(chunks_.front());
                chunks_.pop_front();
                queuedBytes_ -= chunk.size();
                lock.unlock();
                file.append(chunk);
            } else if (done_) {
                lock.unlock();
                return publish(file.finish(), name, size);
            }
        }
    }

    void respond(const HttpResponsePtr& response) {
        Reply reply;
        {
            std::lock_guard lock(mutex_);
            done_ = true;
            chunks_.clear();
            queuedBytes_ = 0;
            reply = std::move(reply_);
        }
        if (response->statusCode() != k201Created) response->setCloseConnection(true);
        reply(response);
    }

    // Updated on the I/O thread and published to the worker by finish().
    std::string name;
    std::size_t size = 0;

private:
    void failLocked(HttpResponsePtr failure) {
        done_ = true;
        failure_ = std::move(failure);
        queuedBytes_ = 0;
        chunks_.clear();
        ready_.notify_one();
    }
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::string> chunks_;
    std::size_t queuedBytes_ = 0;
    bool done_ = false;
    HttpResponsePtr failure_;
    Reply reply_;
};

bool hexId(std::string_view text, std::size_t length) {
    return text.size() == length && text.find_first_not_of("0123456789abcdef") == text.npos;
}

std::string makeId() {
    std::array<unsigned char, 16> random{};
    if (RAND_bytes(random.data(), random.size()) != 1)
        throw std::runtime_error("could not generate video id");
    return drogon::utils::binaryStringToHex(random.data(), random.size(), true);
}

struct Playback {
    explicit Playback(std::shared_ptr<std::atomic<unsigned>> slots) : slots(std::move(slots)) {
        ++*this->slots;
    }
    ~Playback() {
        std::string().swap(bytes);
        --*slots;
    }
    std::shared_ptr<std::atomic<unsigned>> slots;
    std::string bytes;
    std::size_t sent = 0;
};

class SearchSlot {
public:
    explicit SearchSlot(std::shared_ptr<std::atomic<unsigned>> slots) : slots_(std::move(slots)) {
        if (slots_->fetch_add(1) >= 2) {
            --*slots_;
            slots_.reset();
        }
    }
    ~SearchSlot() { if (slots_) --*slots_; }
    bool admitted() const { return bool(slots_); }

private:
    std::shared_ptr<std::atomic<unsigned>> slots_;
};

void playbackHeaders(const HttpResponsePtr& response, const std::string& etag) {
    response->setAllowCompression(false);
    response->addHeader("Accept-Ranges", "bytes");
    response->addHeader("Cache-Control", "no-store");
    response->addHeader("ETag", etag);
}

}  // namespace

struct Videos::Impl {
    explicit Impl(Config config) : config(std::move(config)),
        analysis(this->config.ai ? std::make_unique<Analysis>(this->config) : nullptr) {}

    void dispatch(Reply reply, const char* stage, std::string id, Job job) {
        if (!accepting || !workers.submit([reply, stage, id = std::move(id), job = std::move(job)] {
                reply(execute(stage, id, job));
            })) {
            reply(busy());
        }
    }

    HttpResponsePtr publish(const std::string& path, const std::string& name, std::size_t size) {
        const auto duration = probeMp4(path);
        const auto id = makeId();
        std::lock_guard lock(deletionMutex(id));
        client_c sdk;
        const auto* app = config.appid.c_str();
        const auto* user = config.userid.c_str();
        const auto* file = id.c_str();

        try {
            if (sdk.upload(app, user, file, path.c_str()) != OK)
                throw std::runtime_error("SDK upload or publication confirmation failed");
        } catch (const std::exception& failure) {
            LOG_ERROR << "ClipSearch upload id=" << id << " stage=storage_publish: " << failure.what();
            return unavailable();
        }
        try {
            Database(config.mysql).insert(id, name, duration, size, bool(analysis));
        } catch (const std::exception& failure) {
            LOG_ERROR << "ClipSearch upload id=" << id << " stage=db_insert: " << failure.what();
        }

        Json::Value row;
        try {
            row = Database(config.mysql).find(id, bool(analysis));
        } catch (const std::exception& failure) {
            LOG_ERROR << "ClipSearch upload id=" << id << " stage=db_verify: " << failure.what();
            return unavailable();
        }
        if (!row.isNull()) {
            if (row["name"].asString() == name && row["duration_ms"].asUInt64() == duration &&
                row["size_bytes"].asUInt64() == size) {
                if (analysis && row["analysis_status"].asString() == "analyzing") {
                    try {
                        if (!analysis->enqueue(id)) {
                            LOG_WARN << "ClipSearch analysis id=" << id << " stage=queue: admission refused";
                            if (Database(config.mysql).finishAnalysis(id, "failed"))
                                row["analysis_status"] = "failed";
                        }
                    } catch (const std::exception& failure) {
                        LOG_ERROR << "ClipSearch analysis id=" << id << " stage=enqueue: " << failure.what();
                    }
                }
                return json(std::move(row), k201Created);
            }
            LOG_ERROR << "ClipSearch upload id=" << id << " stage=db_verify: metadata conflict";
            return unavailable();
        }
        try {
            if (sdk.del(app, user, file) != OK)
                LOG_ERROR << "ClipSearch upload id=" << id << " stage=compensate_storage_delete";
        } catch (const std::exception& failure) {
            LOG_ERROR << "ClipSearch upload id=" << id << " stage=compensate_storage_delete: "
                      << failure.what();
        }
        return unavailable();
    }

    void upload(const HttpRequestPtr& request, RequestStreamPtr&& stream, Reply reply) {
        auto rejectRequest = [&](const HttpResponsePtr& response) {
            response->setCloseConnection(true);
            reply(response);
        };
        const auto& contentLength = request->getHeader("content-length");
        if (!contentLength.empty()) {
            std::size_t declared = 0;
            const auto result = std::from_chars(contentLength.data(),
                contentLength.data() + contentLength.size(), declared);
            if (result.ec != std::errc{} || declared > config.maxFileBytes + multipartOverhead)
                return rejectRequest(tooLarge());
        }
        const auto& contentType = request->getHeader("content-type");
        const auto boundary = contentType.find("boundary=");
        if (!stream || request->contentType() != CT_MULTIPART_FORM_DATA ||
            boundary == std::string::npos || boundary + 9 >= contentType.size())
            return rejectRequest(badForm());
        auto upload = std::make_shared<Upload>(reply);

        struct Multipart {
            bool seen = false;
            bool complete = false;
            bool stopped = false;
            std::size_t received = 0;
        };
        auto state = std::make_shared<Multipart>();
        auto reject = [upload, state](HttpResponsePtr response) {
            state->stopped = true;
            upload->finish(std::move(response));
        };
        auto parser = RequestStreamReader::newMultipartReader(request,
            [upload, state, reject](MultipartHeader header) {
                if (state->stopped) return;
                auto& name = header.filename;
                name.erase(0, name.find_last_of("/\\") + 1);
                if (state->seen || header.name != "file" || name.empty() ||
                    name.size() > 1020 || utils::utf8Length(name) > 255 ||
                    name.find_first_of("\r\n") != std::string::npos ||
                    name.find('\0') != std::string::npos) {
                    reject(badForm());
                    return;
                }
                state->seen = true;
                upload->name = std::move(name);
            },
            [this, upload, state, reject](const char* data, std::size_t size) {
                if (state->stopped || size == 0) return;
                if (size > config.maxFileBytes - upload->size) {
                    reject(tooLarge());
                    return;
                }
                upload->size += size;
                if (!upload->append({data, size})) state->stopped = true;
            },
            [state, reject](std::exception_ptr failure) {
                if (state->stopped) return;
                if (failure) reject(badForm());
                else state->complete = true;
            });
        auto reader = RequestStreamReader::newReader(
            [this, upload, state, parser, reject](const char* data, std::size_t length) {
                while (length && !state->stopped) {
                    const auto chunk = std::min(length, std::size_t{16 * 1024});
                    state->received += chunk;
                    if (state->received > config.maxFileBytes + multipartOverhead) {
                        reject(tooLarge());
                        break;
                    }
                    parser->onStreamData(data, chunk);
                    // The parser can retain a boundary tail, plus incomplete part headers.
                    if (!state->stopped && state->received - upload->size > multipartOverhead)
                        reject(tooLarge());
                    data += chunk;
                    length -= chunk;
                }
            },
            [upload, state, reject](std::exception_ptr failure) {
                if (state->stopped) return;
                if (failure || !state->complete || !state->seen || upload->size == 0)
                    reject(badForm());
                else
                    upload->finish();
            });
        if (!accepting || !uploads.submit([this, upload] {
                auto response = execute("upload", "", [&] {
                    return upload->stage(config.uploadDir, accepting,
                        [this](const auto& path, const auto& name, auto size) {
                            return publish(path, name, size);
                        });
                });
                upload->respond(response);
            })) return rejectRequest(busy());
        stream->setStreamReader(std::move(reader));
    }

    HttpResponsePtr stream(const std::string& id, const HttpRequestPtr& request) {
        const auto video = Database(config.mysql).find(id);
        if (video.isNull()) return missing();
        client_c sdk;
        const auto* app = config.appid.c_str();
        const auto* user = config.userid.c_str();
        const auto* file = id.c_str();
        long long size = 0;
        std::string digest;
        if (sdk.filemeta(app, user, file, &size, digest) != OK || size <= 0 ||
            static_cast<unsigned long long>(size) != video["size_bytes"].asUInt64() ||
            !hexId(digest, 64))
            throw std::runtime_error("SDK filemeta failed or disagrees with business metadata");
        const auto total = std::to_string(size);
        const auto etag = "\"" + digest + "\"";
        const auto& ifRange = request->getHeader("if-range");
        const bool matches = request->headers().count("if-range") == 0 || ifRange == etag;
        const auto range = selectRange(request->getHeader("range"), matches, size);
        if (range.kind == ByteRange::Kind::invalid) {
            auto response = error(k416RequestedRangeNotSatisfiable, "请求的字节范围无效");
            response->addHeader("Content-Range", "bytes */" + total);
            playbackHeaders(response, etag);
            return response;
        }
        const auto length = range.last - range.first + 1;
        if (length > maxVideoBytes) throw std::runtime_error("playback exceeds 32 MiB");
        std::shared_ptr<Playback> playback;
        {
            std::lock_guard lock(playbackAdmission);
            if (*playbackSlots >= 3) return busy();
            playback = std::make_shared<Playback>(playbackSlots);
        }
        playback->bytes.reserve(length);
        constexpr std::size_t block = 1024 * 1024;
        for (std::size_t offset = 0; offset < length;) {
            const auto wanted = std::min(block, length - offset);
            char* bytes = nullptr;
            long long received = 0;
            const auto result = sdk.download(app, user, file, range.first + offset,
                                             wanted, &bytes, &received);
            auto buffer = std::unique_ptr<char, decltype(&std::free)>(bytes, std::free);
            if (result != OK || !buffer || received != static_cast<long long>(wanted))
                throw std::runtime_error("SDK range download failed");
            playback->bytes.append(buffer.get(), wanted);
            offset += wanted;
        }

        auto response = HttpResponse::newStreamResponse(
            [playback = std::move(playback)](char* buffer, std::size_t max) -> std::size_t {
                if (!buffer) return 0;  // Trantor drops its callback on completion or disconnect.
                const auto count = std::min(max, playback->bytes.size() - playback->sent);
                std::memcpy(buffer, playback->bytes.data() + playback->sent, count);
                playback->sent += count;
                return count;
            }, "", CT_CUSTOM, "video/mp4");
        playbackHeaders(response, etag);
        response->addHeader("Content-Disposition", "inline");
        response->addHeader("Content-Length", std::to_string(length));
        if (range.kind == ByteRange::Kind::partial) {
            response->setStatusCode(k206PartialContent);
            response->addHeader("Content-Range", "bytes " + std::to_string(range.first) +
                                "-" + std::to_string(range.last) + "/" + total);
        }
        return response;
    }

    std::mutex& deletionMutex(const std::string& id) {
        return deletionLocks[std::hash<std::string>{}(id) % deletionLocks.size()];
    }

    HttpResponsePtr thumbnail(const std::string& id, std::optional<unsigned int> frame = std::nullopt) {
        auto visible = [&] {
            const auto row = Database(config.mysql).find(id, true);
            return !row.isNull() && row["analysis_status"].asString() == "completed";
        };
        if (!analysis || !visible()) return missing();
        const auto upstream = frame ? analysis->frame(id, *frame) : analysis->cover(id);
        if (upstream->statusCode() == k404NotFound || !visible()) return missing();
        const auto body = upstream->body();
        if (upstream->statusCode() != k200OK || upstream->getHeader("content-type") != "image/jpeg" ||
            body.size() < 4 || body.size() > 1024 * 1024 || body.substr(0, 2) != "\xff\xd8")
            throw std::runtime_error("invalid AI cover response");
        auto response = HttpResponse::newHttpResponse(k200OK, CT_IMAGE_JPG);
        response->addHeader("Cache-Control", "no-store");
        response->setBody(std::string(body));
        return response;
    }

    HttpResponsePtr findMatches(std::string_view body, ContentType type) {
        Json::Value query;
        try {
            query = type == CT_APPLICATION_JSON ? textQuery(body) : imageQuery(body, type);
        } catch (const SearchInputError& failure) {
            return error(failure.status, failure.what());
        }
        if (!analysis) return unavailable();
        const auto candidates = Database(config.mysql).searchableIds();
        auto& ids = query["video_ids"];
        ids = Json::Value(Json::arrayValue);
        for (const auto& id : candidates) ids.append(id);
        const auto upstream = analysis->search(query);
        switch (upstream->statusCode()) {
        case k400BadRequest: return error(k400BadRequest, "无法读取搜索文字或图片");
        case k413RequestEntityTooLarge:
            return error(k413RequestEntityTooLarge, "搜索内容超出大小或像素限制");
        case k415UnsupportedMediaType: return error(k415UnsupportedMediaType, "不支持的搜索类型");
        case k503ServiceUnavailable: return busy();
        case k200OK: break;
        default: throw std::runtime_error("AI search HTTP " + std::to_string(upstream->statusCode()));
        }
        const auto data = upstream->getJsonObject();
        if (!data || !data->isObject() || !(*data)["results"].isArray() ||
            (*data)["results"].size() > maxSearchResults)
            throw std::runtime_error("invalid AI search response");
        const auto& matches = (*data)["results"];
        std::vector<std::string> matchedIds;
        double previous = std::numeric_limits<double>::infinity();
        for (const auto& item : matches) {
            if (!item.isObject() || !item["video_id"].isString() ||
                !item["frame_index"].isUInt() || item["frame_index"].asUInt() >= maxFrameCount ||
                !item["timestamp_ms"].isUInt64() || !item["score"].isNumeric() ||
                !std::isfinite(item["score"].asDouble()) || item["score"].asDouble() > previous)
                throw std::runtime_error("invalid AI frame match");
            previous = item["score"].asDouble();
            const auto id = item["video_id"].asString();
            if (std::find(candidates.begin(), candidates.end(), id) == candidates.end())
                throw std::runtime_error("AI match outside candidate set");
            matchedIds.push_back(id);
        }
        std::map<std::string, std::string> names;
        if (!matchedIds.empty()) names = Database(config.mysql).searchableNames(matchedIds);
        Json::Value result(Json::objectValue);
        result["results"] = Json::Value(Json::arrayValue);
        for (const auto& item : matches) {
            const auto id = item["video_id"].asString();
            const auto name = names.find(id);
            if (name == names.end()) continue;
            Json::Value frame(Json::objectValue);
            frame["video_id"] = id;
            frame["video_name"] = name->second;
            frame["frame_index"] = item["frame_index"];
            frame["timestamp_ms"] = item["timestamp_ms"];
            frame["score"] = item["score"];
            frame["thumbnail_url"] = "/api/videos/" + id + "/frames/" +
                std::to_string(item["frame_index"].asUInt());
            result["results"].append(std::move(frame));
        }
        return json(std::move(result));
    }

    void acceptSearch(const HttpRequestPtr& request, RequestStreamPtr&& stream, Reply reply,
                      bool image) {
        auto reject = [&](HttpResponsePtr response) {
            response->setCloseConnection(true);
            reply(response);
        };
        const auto type = request->contentType();
        if (image && type != CT_IMAGE_JPG && type != CT_IMAGE_PNG)
            return reject(error(k415UnsupportedMediaType, "图片搜索仅支持 JPEG 或 PNG"));
        if (!image && type != CT_APPLICATION_JSON)
            return reject(error(k415UnsupportedMediaType, "搜索文字需要 application/json"));
        const auto limit = image ? maxImageSearchBody : maxTextSearchBody;
        const auto& length = request->getHeader("content-length");
        if (!length.empty()) {
            std::size_t size = 0;
            const auto parsed = std::from_chars(length.data(), length.data() + length.size(), size);
            if (parsed.ec != std::errc{} || parsed.ptr != length.data() + length.size())
                return reject(error(k400BadRequest, "无效的请求长度"));
            if (size > limit)
                return reject(error(k413RequestEntityTooLarge, "搜索请求过大"));
        }
        if (!stream) return reject(error(k400BadRequest, "缺少搜索内容"));
        auto slot = std::make_shared<SearchSlot>(searchSlots);
        if (!accepting || !slot->admitted()) return reject(busy());
        struct Body {
            std::string bytes;
            bool overflow = false;
        };
        auto body = std::make_shared<Body>();
        stream->setStreamReader(RequestStreamReader::newReader(
            [body, limit](const char* data, std::size_t length) {
                if (body->overflow) return;
                if (length > limit - body->bytes.size()) {
                    body->overflow = true;
                    return;
                }
                body->bytes.append(data, length);
            },
            [this, body, slot, type, reply = std::move(reply)](std::exception_ptr failure) mutable {
                if (body->overflow)
                    return reply(error(k413RequestEntityTooLarge, "搜索请求过大"));
                if (failure) return reply(error(k400BadRequest, "未完整收到搜索内容"));
                dispatch(std::move(reply), "search", "", [this, body, slot, type] {
                    return findMatches(body->bytes, type);
                });
            }));
    }

    HttpResponsePtr remove(const std::string& id) {
        std::lock_guard lock(deletionMutex(id));
        const char* stage = "db_hide";
        try {
            Database::Deletion state;
            {
                Database database(config.mysql);
                database.hide(id);
                stage = "db_deletion_state";
                state = database.deletionState(id);
            }
            if (state == Database::Deletion::missing) return missing();
            if (analysis) analysis->revoke(id);
            if (state == Database::Deletion::pending) {
                stage = "storage_delete";
                client_c sdk;
                if (sdk.del(config.appid.c_str(), config.userid.c_str(), id.c_str()) != OK)
                    throw std::runtime_error("SDK did not confirm delete");
                stage = "db_confirm_delete";
                Database(config.mysql).confirmDeletion(id);
            }
        } catch (const std::exception& failure) {
            LOG_ERROR << "ClipSearch delete id=" << id << " stage=" << stage << ": " << failure.what();
            return std::string_view(stage) == "db_hide" ? unavailable() : cleanupPending();
        }
        return HttpResponse::newHttpResponse(k204NoContent, CT_NONE);
    }

    const Config config;
    std::unique_ptr<Analysis> analysis;
    std::atomic<bool> accepting{true};
    std::mutex playbackAdmission;
    std::shared_ptr<std::atomic<unsigned>> playbackSlots = std::make_shared<std::atomic<unsigned>>(0);
    std::shared_ptr<std::atomic<unsigned>> searchSlots = std::make_shared<std::atomic<unsigned>>(0);
    std::array<std::mutex, 64> deletionLocks;
    Workers workers{4, 20};
    Workers uploads{2, 2};
};

Videos::Videos(Config config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Videos::~Videos() = default;

void Videos::registerRoutes() {
    auto* service = impl_.get();
    auto& framework = app();
    framework.setCustomErrorHandler([](HttpStatusCode code, const HttpRequestPtr& request) {
        if (request && request->path().compare(0, 5, "/api/") == 0)
            return error(code, "API 请求失败");
        return HttpResponse::newHttpResponse(code, CT_NONE);
    });
    framework.registerHandler("/api/videos",
        [service](const HttpRequestPtr&, Reply&& reply) {
            service->dispatch(std::move(reply), "list", "", [service] {
                return json(Database(service->config.mysql).list(bool(service->analysis)));
            });
        }, {Get});
    framework.registerHandler("/api/videos",
        [service](const HttpRequestPtr& request, RequestStreamPtr&& stream, Reply&& reply) {
            service->upload(request, std::move(stream), std::move(reply));
        }, {Post});
    framework.registerHandler("/api/videos/{1}",
        [service](const HttpRequestPtr&, Reply&& reply, std::string id) {
            if (!hexId(id, 32)) return reply(missing());
            service->dispatch(std::move(reply), "detail", id, [service, id] {
                auto video = Database(service->config.mysql).find(id, bool(service->analysis));
                return video.isNull() ? missing() : json(std::move(video));
            });
        }, {Get});
    framework.registerHandler("/api/videos/{1}/cover",
        [service](const HttpRequestPtr&, Reply&& reply, std::string id) {
            if (!hexId(id, 32)) return reply(missing());
            service->dispatch(std::move(reply), "cover", id, [service, id] {
                return service->thumbnail(id);
            });
        }, {Get});
    framework.registerHandler("/api/videos/{1}/frames/{2}",
        [service](const HttpRequestPtr&, Reply&& reply, std::string id, std::string index) {
            unsigned int number = 0;
            const auto parsed = std::from_chars(index.data(), index.data() + index.size(), number);
            if (!hexId(id, 32) || index.size() > 4 || parsed.ec != std::errc{} ||
                parsed.ptr != index.data() + index.size() || number >= maxFrameCount)
                return reply(missing());
            service->dispatch(std::move(reply), "frame", id, [service, id, number] {
                return service->thumbnail(id, number);
            });
        }, {Get});
    framework.registerHandler("/api/search/text",
        [service](const HttpRequestPtr& request, RequestStreamPtr&& stream, Reply&& reply) {
            service->acceptSearch(request, std::move(stream), std::move(reply), false);
        }, {Post});
    framework.registerHandler("/api/search/image",
        [service](const HttpRequestPtr& request, RequestStreamPtr&& stream, Reply&& reply) {
            service->acceptSearch(request, std::move(stream), std::move(reply), true);
        }, {Post});
    framework.registerHandler("/api/videos/{1}/stream",
        [service](const HttpRequestPtr& request, Reply&& reply, std::string id) {
            if (!hexId(id, 32)) return reply(missing());
            service->dispatch(std::move(reply), "playback", id, [service, id, request] {
                return service->stream(id, request);
            });
        }, {Get});
    framework.registerHandler("/api/videos/{1}",
        [service](const HttpRequestPtr&, Reply&& reply, std::string id) {
            if (!hexId(id, 32)) return reply(missing());
            service->dispatch(std::move(reply), "delete", id, [service, id] {
                return service->remove(id);
            });
        }, {Delete});
}

void Videos::stopAccepting() {
    impl_->accepting = false;
    if (impl_->analysis) impl_->analysis->close();
    impl_->uploads.close();
    impl_->workers.close();
}

bool Videos::idle() const {
    return impl_->uploads.idle() && impl_->workers.idle() &&
        (!impl_->analysis || impl_->analysis->idle());
}

}  // namespace clipsearch
