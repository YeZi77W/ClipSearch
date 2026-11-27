#pragma once

#include <json/json.h>
#include <mysql.h>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace clipsearch {

struct MysqlConfig {
    std::string host;
    unsigned int port;
    std::string user;
    std::string password;
    std::string database;
};

class Database {
public:
    explicit Database(const MysqlConfig& config);
    Json::Value list(bool analysis = false);
    Json::Value find(const std::string& id, bool analysis = false);
    void insert(const std::string& id, const std::string& name,
                unsigned long long duration, unsigned long long size, bool analysis = false);
    bool finishAnalysis(const std::string& id, const char* status);
    std::vector<std::string> recoverInterruptedAnalysis();
    std::vector<std::string> searchableIds();
    std::map<std::string, std::string> searchableNames(const std::vector<std::string>& ids);
    enum class Deletion { missing, pending, cleared };
    void hide(const std::string& id);
    Deletion deletionState(const std::string& id);
    void confirmDeletion(const std::string& id);

private:
    using Row = std::vector<std::string>;
    std::vector<Row> execute(const char* sql, const std::vector<std::string>& params,
                             unsigned int columns = 0, unsigned long long* affected = nullptr);
    static Json::Value video(const Row& row);
    std::unique_ptr<MYSQL, decltype(&mysql_close)> connection_;
};

}  // namespace clipsearch
