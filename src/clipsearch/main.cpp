#include "videos.h"
#include "search.h"

#include <lib_acl.hpp>
#include "01_types.h"
#include "02_proto.h"
#include "03_util.h"
#include "07_client.h"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <cstdlib>
#include <pthread.h>
#include <regex>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

namespace {

struct Signals {
    int fd;
    Signals() {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        if (pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0)
            throw std::runtime_error("could not block shutdown signals");
        fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
        if (fd < 0) throw std::runtime_error("could not open shutdown signal descriptor");
    }
    ~Signals() { close(fd); }
};

struct MysqlLibrary {
    MysqlLibrary() {
        if (mysql_library_init(0, nullptr, nullptr))
            throw std::runtime_error("mysql_library_init failed");
    }
    ~MysqlLibrary() { mysql_library_end(); }
};

struct Sdk {
    explicit Sdk(const std::string& tracker) {
        acl::acl_cpp_init();
        if (client_c::init(tracker.c_str()) != OK) throw std::runtime_error("SDK init failed");
    }
    ~Sdk() {
        try {
            if (!client_c::deinit_checked()) LOG_ERROR << "SDK shutdown was incomplete";
        } catch (const std::exception& error) {
            LOG_ERROR << "SDK shutdown failed: " << error.what();
        }
    }
};

std::string getString(const Json::Value& data, const char* key, bool allowEmpty = false) {
    const auto& field = data[key];
    if (!field.isString()) throw std::runtime_error(std::string("expected string: ") + key);
    auto value = field.asString();
    if ((!allowEmpty && value.empty()) || value.find('\0') != std::string::npos)
        throw std::runtime_error(std::string("invalid config field: ") + key);
    return value;
}

unsigned int getNumber(const Json::Value& data, const char* key, unsigned int max) {
    const auto& value = data[key];
    if (!value.isUInt() || value.asUInt() == 0 || value.asUInt() > max)
        throw std::runtime_error(std::string("invalid config field: ") + key);
    return value.asUInt();
}

clipsearch::Config loadConfig(const std::string& path) {
    Json::Value root;
    Json::CharReaderBuilder reader;
    reader["rejectDupKeys"] = true;
    reader["failIfExtra"] = true;
    std::ifstream file(path);
    std::string errors;
    if (!file || !Json::parseFromStream(reader, file, &root, &errors) || !root.isObject())
        throw std::runtime_error("could not read ClipSearch JSON config");
    const auto& db = root["mysql"];
    clipsearch::Config config{
        getString(root, "listen_address"),
        static_cast<unsigned short>(getNumber(root, "listen_port", 65535)),
        getString(root, "tracker"), getString(root, "appid"), getString(root, "userid"),
        {getString(db, "host"), getNumber(db, "port", 65535), getString(db, "user"),
         getString(db, "password", true), getString(db, "database")},
        getString(root, "upload_dir"), getNumber(root, "max_file_bytes", clipsearch::maxVideoBytes),
        std::nullopt
    };
    if (root.isMember("ai")) {
        const auto& ai = root["ai"];
        if (!ai.isObject()) throw std::runtime_error("ai must be an object");
        const char* tokenEnv = std::getenv("CLIPSEARCH_AI_TOKEN");
        const std::string token = tokenEnv ? tokenEnv : "";
        if (token.empty() || std::any_of(token.begin(), token.end(),
                [](unsigned char c) { return c < 33 || c > 126; }))
            throw std::runtime_error("CLIPSEARCH_AI_TOKEN must be a nonempty ASCII token");
        const auto url = getString(ai, "base_url");
        const std::regex origin(R"(^https?://[A-Za-z0-9.-]+(?::([0-9]{1,5}))?/?$)");
        std::smatch match;
        if (!std::regex_match(url, match, origin) ||
            (match[1].matched && (std::stoi(match[1].str()) == 0 || std::stoi(match[1].str()) > 65535)))
            throw std::runtime_error("ai.base_url must be an HTTP(S) origin");
        const std::filesystem::path scratch = getString(ai, "scratch_dir");
        if (!scratch.is_absolute() || !std::filesystem::is_directory(scratch) ||
            access(scratch.c_str(), W_OK | X_OK) != 0)
            throw std::runtime_error("ai.scratch_dir must be an existing writable absolute directory");
        config.ai = clipsearch::AiConfig{url, scratch, getNumber(ai, "request_timeout_sec", 1800), token};
    }
    if (config.appid.size() >= APPID_SIZE || config.userid.size() >= USERID_SIZE ||
        valid(config.appid.c_str()) != OK || valid(config.userid.c_str()) != OK)
        throw std::runtime_error("appid or userid is invalid for the storage SDK");
    if (!config.uploadDir.is_absolute() || !std::filesystem::is_directory(config.uploadDir) ||
        access(config.uploadDir.c_str(), W_OK | X_OK) != 0)
        throw std::runtime_error("upload_dir must be an existing writable absolute directory");
    return config;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        std::string configPath, webPath;
        for (int i = 1; i + 1 < argc; i += 2) {
            const std::string option = argv[i];
            if (option == "--config" && configPath.empty()) configPath = argv[i + 1];
            else if (option == "--web-root" && webPath.empty()) webPath = argv[i + 1];
            else throw std::runtime_error("invalid command line");
        }
        if (argc != 5 || configPath.empty() || webPath.empty()) {
            std::cerr << "Usage: clipsearch_server --config <file> --web-root <directory>\n";
            return 2;
        }
        const auto config = loadConfig(configPath);
        const auto webRoot = std::filesystem::canonical(webPath);
        if (!std::filesystem::is_regular_file(webRoot / "index.html"))
            throw std::runtime_error("web root must contain the Vite build's index.html");
        const auto spool = config.uploadDir / "drogon";
        std::filesystem::create_directories(spool);

        Signals signals;
        MysqlLibrary mysql;
        Sdk sdk(config.tracker);
        clipsearch::Videos videos(config);
        auto& app = drogon::app();
        app.disableSigtermHandling()
            .setThreadNum(2)
            .setDocumentRoot(webRoot.string())
            .setHomePage("index.html")
            .setUploadPath(spool.string())
            .setClientMaxMemoryBodySize(clipsearch::maxMemoryBody)
            .setClientMaxBodySize(std::max(config.maxFileBytes + 2 * clipsearch::multipartOverhead,
                                          clipsearch::maxImageSearchBody + clipsearch::multipartOverhead))
            .setIdleConnectionTimeout(30)
            .enableRequestStream()
            .enableCompressedRequest(false)
            .addListener(config.listenAddress, config.listenPort);
        videos.registerRoutes();
        bool stopping = false;
        app.getLoop()->runEvery(0.1, [&] {
            signalfd_siginfo event{};
            if (!stopping && read(signals.fd, &event, sizeof(event)) == sizeof(event)) {
                stopping = true;
                videos.stopAccepting();
            }
            if (stopping && videos.idle()) app.quit();
        });
        app.run();
    } catch (const std::exception& error) {
        std::cerr << "ClipSearch: " << error.what() << '\n';
        return 1;
    }
}
