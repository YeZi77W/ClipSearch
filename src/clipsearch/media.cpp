#include "media.h"

#include <json/json.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <fcntl.h>
#include <locale>
#include <memory>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace clipsearch {
namespace {

struct Pipe {
    int ends[2];
    Pipe() {
        if (pipe2(ends, O_CLOEXEC) != 0) throw std::runtime_error("ffprobe pipe failed");
    }
    ~Pipe() {
        close(ends[0]);
        if (ends[1] >= 0) close(ends[1]);
    }
};

struct SpawnActions {
    posix_spawn_file_actions_t actions;
    SpawnActions() {
        if (posix_spawn_file_actions_init(&actions) != 0)
            throw std::runtime_error("ffprobe spawn actions failed");
    }
    ~SpawnActions() { posix_spawn_file_actions_destroy(&actions); }
};

struct Child {
    pid_t pid = -1;
    ~Child() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
};

std::string probeJson(const std::string& path, int& status) {
    Pipe output;
    SpawnActions spawn;
    if (posix_spawn_file_actions_adddup2(&spawn.actions, output.ends[1], STDOUT_FILENO) ||
        posix_spawn_file_actions_addopen(&spawn.actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) ||
        posix_spawn_file_actions_addopen(&spawn.actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0)) {
        throw std::runtime_error("ffprobe stdio setup failed");
    }
    const char* args[] = {
        "ffprobe", "-v", "error", "-protocol_whitelist", "file",
        "-format_whitelist", "mov", "-enable_drefs", "0", "-use_absolute_path", "0",
        "-show_error", "-show_entries",
        "format=format_name,duration:format_tags=major_brand:stream=codec_type,codec_name:"
        "stream_disposition=attached_pic",
        "-of", "json", "-i", path.c_str(), nullptr
    };
    std::array<char*, std::size(args)> argv{};
    std::transform(std::begin(args), std::end(args), argv.begin(),
                   [](const char* arg) { return const_cast<char*>(arg); });
    Child child;
    pid_t pid = -1;
    if (posix_spawnp(&pid, argv[0], &spawn.actions, nullptr, argv.data(), environ) != 0)
        throw std::runtime_error("could not start ffprobe");
    child.pid = pid;
    close(output.ends[1]);
    output.ends[1] = -1;
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    std::string result;
    char buffer[4096];
    for (;;) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now()).count();
        if (remaining <= 0) throw std::runtime_error("ffprobe timed out");
        pollfd descriptor{output.ends[0], POLLIN, 0};
        const auto ready = poll(&descriptor, 1, static_cast<int>(remaining));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) throw std::runtime_error("ffprobe output wait failed or timed out");
        const auto count = read(output.ends[0], buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::runtime_error("ffprobe output read failed");
        if (count == 0) break;
        if (result.size() + static_cast<std::size_t>(count) > 65536) throw UnsupportedMedia();
        result.append(buffer, static_cast<std::size_t>(count));
    }
    while (Clock::now() < deadline) {
        const auto waited = waitpid(child.pid, &status, WNOHANG);
        if (waited == child.pid) {
            child.pid = -1;
            return result;
        }
        if (waited < 0 && errno != EINTR) throw std::runtime_error("ffprobe wait failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    throw std::runtime_error("ffprobe timed out");
}

bool mp4Brand(std::string_view brand) {
    return brand == "isom" || brand == "mp41" || brand == "mp42" || brand == "avc1" ||
           brand == "M4V " || brand == "M4VH" || brand == "MSNV" || brand == "dash" ||
           brand == "cmfc" || brand == "cmfs" ||
           (brand.size() == 4 && brand.substr(0, 3) == "iso" &&
            brand[3] >= '2' && brand[3] <= '9');
}

std::string_view trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

bool parseNumber(std::string_view input, std::size_t& number) {
    if (input.empty()) return false;
    const auto end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, number);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

}  // namespace

std::uint64_t probeMp4(const std::string& path) {
    int status = 0;
    const auto output = probeJson(path, status);
    Json::CharReaderBuilder builder;
    Json::Value metadata;
    std::string errors;
    auto reader = std::unique_ptr<Json::CharReader>(builder.newCharReader());
    if (!WIFEXITED(status) ||
        !reader->parse(output.data(), output.data() + output.size(), &metadata, &errors) ||
        !metadata.isObject()) {
        throw std::runtime_error("ffprobe failed or returned invalid JSON");
    }
    if (WEXITSTATUS(status) != 0) {
        const auto& error = metadata["error"]["code"];
        // FFmpeg reports INVALIDDATA, an unknown demuxer, or EINVAL for unsupported input.
        if (error.isInt() &&
            (error.asInt() == -1094995529 || error.asInt() == -1296385272 ||
             error.asInt() == -EINVAL)) {
            throw UnsupportedMedia();
        }
        throw std::runtime_error("ffprobe failed with exit code " + std::to_string(WEXITSTATUS(status)));
    }
    const auto& format = metadata["format"];
    const auto formatNames = "," + format.get("format_name", "").asString() + ",";
    if (formatNames.find(",mp4,") == std::string::npos ||
        !mp4Brand(format["tags"].get("major_brand", "").asString())) {
        throw UnsupportedMedia();
    }
    bool video = false;
    for (const auto& stream : metadata["streams"]) {
        const auto type = stream.get("codec_type", "").asString();
        const auto codec = stream.get("codec_name", "").asString();
        if (type == "video" && stream["disposition"].get("attached_pic", 0).asInt() == 0) {
            if (codec != "h264") throw UnsupportedMedia();
            video = true;
        }
        if (type == "audio" && codec != "aac") throw UnsupportedMedia();
    }
    std::istringstream duration(format.get("duration", "").asString());
    duration.imbue(std::locale::classic());
    double seconds = 0;
    if (!video || !(duration >> seconds) || !duration.eof() || !std::isfinite(seconds) ||
        seconds <= 0 || seconds >= 9.0e15) {
        throw UnsupportedMedia();
    }
    return static_cast<std::uint64_t>(std::max(1.0, std::round(seconds * 1000)));
}

ByteRange selectRange(std::string_view header, bool ifRangeMatches, std::size_t size) {
    using Kind = ByteRange::Kind;
    const ByteRange full{Kind::full, 0, size == 0 ? 0 : size - 1};
    const ByteRange invalid{Kind::invalid, 0, 0};
    header = trim(header);
    const auto equals = header.find('=');
    if (!ifRangeMatches || equals == std::string_view::npos ||
        header.find(',') != std::string_view::npos) return full;
    const auto unit = trim(header.substr(0, equals));
    constexpr std::string_view bytes = "bytes";
    if (!std::equal(unit.begin(), unit.end(), bytes.begin(), bytes.end(),
                    [](char a, char b) { return a == b || a == b - ('a' - 'A'); })) return full;

    const auto interval = trim(header.substr(equals + 1));
    const auto dash = interval.find('-');
    if (size == 0 || dash == std::string_view::npos) return invalid;
    std::size_t first = 0;
    std::size_t last = size - 1;
    const auto right = interval.substr(dash + 1);
    if (dash == 0) {
        std::size_t suffix = 0;
        if (!parseNumber(right, suffix) || suffix == 0) return invalid;
        first = size - std::min(suffix, size);
    } else {
        if (!parseNumber(interval.substr(0, dash), first) || first >= size) return invalid;
        if (!right.empty() && (!parseNumber(right, last) || last < first)) return invalid;
        last = std::min(last, size - 1);
    }
    return {Kind::partial, first, last};
}

}  // namespace clipsearch
