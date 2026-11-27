#include "database.h"

#include <array>
#include <stdexcept>

namespace clipsearch {
namespace {

// MySQL expects per-thread state to be released after the final connection.
struct MysqlThread {
    MysqlThread() {
        if (mysql_thread_init()) throw std::runtime_error("mysql_thread_init failed");
    }
    ~MysqlThread() { mysql_thread_end(); }
};

MYSQL* makeConnection() {
    thread_local MysqlThread thread;
    auto* connection = mysql_init(nullptr);
    if (!connection) throw std::runtime_error("mysql_init failed");
    return connection;
}

std::string videoQuery(bool analysis) {
    return std::string("SELECT id, name, duration_ms, size_bytes,"
                       " DATE_FORMAT(created_at, '%Y-%m-%dT%H:%i:%s.%fZ'), ") +
        (analysis ? "COALESCE(analysis_status, '')" : "''") + " FROM videos";
}

}  // namespace

Database::Database(const MysqlConfig& config)
    : connection_(makeConnection(), mysql_close) {
    unsigned int timeout = 5;
    auto* connection = connection_.get();
    if (mysql_options(connection, MYSQL_OPT_CONNECT_TIMEOUT, &timeout) ||
        mysql_options(connection, MYSQL_OPT_READ_TIMEOUT, &timeout) ||
        mysql_options(connection, MYSQL_OPT_WRITE_TIMEOUT, &timeout) ||
        mysql_options(connection, MYSQL_SET_CHARSET_NAME, "utf8mb4") ||
        !mysql_real_connect(connection, config.host.c_str(), config.user.c_str(),
                            config.password.c_str(), config.database.c_str(),
                            config.port, nullptr, 0)) {
        throw std::runtime_error("business MySQL connection failed (code " +
                                 std::to_string(mysql_errno(connection)) + ")");
    }
}

std::vector<Database::Row> Database::execute(
    const char* sql, const std::vector<std::string>& params, unsigned int columns,
    unsigned long long* affected) {
    auto stmt = std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)>(
        mysql_stmt_init(connection_.get()), mysql_stmt_close);
    if (!stmt) throw std::runtime_error("mysql_stmt_init failed");
    auto check = [&](bool failed) {
        if (failed) {
            throw std::runtime_error("business MySQL statement failed (code " +
                                     std::to_string(mysql_stmt_errno(stmt.get())) + ")");
        }
    };
    check(mysql_stmt_prepare(stmt.get(), sql, std::char_traits<char>::length(sql)) != 0);
    std::vector<MYSQL_BIND> input(params.size());
    std::vector<unsigned long> lengths(params.size());
    std::size_t index = 0;
    for (const auto& param : params) {
        lengths[index] = static_cast<unsigned long>(param.size());
        input[index].buffer_type = MYSQL_TYPE_STRING;
        input[index].buffer = const_cast<char*>(param.data());
        input[index].buffer_length = lengths[index];
        input[index].length = &lengths[index];
        ++index;
    }
    if (!input.empty()) check(mysql_stmt_bind_param(stmt.get(), input.data()) != 0);
    check(mysql_stmt_execute(stmt.get()) != 0);
    if (affected) *affected = mysql_stmt_affected_rows(stmt.get());
    std::vector<Row> rows;
    if (columns == 0) return rows;

    // The widest column is a 255-character utf8mb4 name.
    std::vector<std::array<char, 1024>> buffers(columns);
    std::vector<MYSQL_BIND> output(columns);
    std::vector<unsigned long> outputLengths(columns);
    for (unsigned int i = 0; i < columns; ++i) {
        output[i].buffer_type = MYSQL_TYPE_STRING;
        output[i].buffer = buffers[i].data();
        output[i].buffer_length = buffers[i].size();
        output[i].length = &outputLengths[i];
    }
    check(mysql_stmt_bind_result(stmt.get(), output.data()) != 0);
    for (;;) {
        int status = mysql_stmt_fetch(stmt.get());
        if (status == MYSQL_NO_DATA) break;
        check(status != 0);
        Row& row = rows.emplace_back();
        for (unsigned int i = 0; i < columns; ++i) {
            row.emplace_back(buffers[i].data(), outputLengths[i]);
        }
    }
    return rows;
}

Json::Value Database::video(const Row& row) {
    Json::Value data(Json::objectValue);
    data["id"] = row[0];
    data["name"] = row[1];
    data["duration_ms"] = Json::UInt64(std::stoull(row[2]));
    data["size_bytes"] = Json::UInt64(std::stoull(row[3]));
    data["created_at"] = row[4];
    data["analysis_status"] = row[5].empty() ? Json::Value() : Json::Value(row[5]);
    data["cover_url"] = row[5] == "completed"
        ? Json::Value("/api/videos/" + row[0] + "/cover") : Json::Value();
    return data;
}

Json::Value Database::list(bool analysis) {
    const auto sql = videoQuery(analysis) +
        " WHERE deleted_at IS NULL ORDER BY created_at DESC, id DESC";
    Json::Value data(Json::arrayValue);
    for (const auto& row : execute(sql.c_str(), {}, 6)) data.append(video(row));
    return data;
}

Json::Value Database::find(const std::string& id, bool analysis) {
    const auto sql = videoQuery(analysis) + " WHERE id = ? AND deleted_at IS NULL";
    const auto rows = execute(sql.c_str(), {id}, 6);
    return rows.empty() ? Json::Value() : video(rows.front());
}

void Database::insert(const std::string& id, const std::string& name,
                      unsigned long long duration, unsigned long long size, bool analysis) {
    execute(analysis
            ? "INSERT INTO videos (id, name, duration_ms, size_bytes, created_at, analysis_status)"
              " VALUES (?, ?, ?, ?, UTC_TIMESTAMP(6), 'analyzing')"
            : "INSERT INTO videos (id, name, duration_ms, size_bytes, created_at)"
              " VALUES (?, ?, ?, ?, UTC_TIMESTAMP(6))",
            {id, name, std::to_string(duration), std::to_string(size)});
}

bool Database::finishAnalysis(const std::string& id, const char* status) {
    unsigned long long affected = 0;
    execute("UPDATE videos SET analysis_status = ? WHERE id = ?"
            " AND deleted_at IS NULL AND analysis_status = 'analyzing'",
            {status, id}, 0, &affected);
    return affected == 1;
}

std::vector<std::string> Database::recoverInterruptedAnalysis() {
    const auto rows = execute("SELECT id FROM videos WHERE analysis_status = 'analyzing'", {}, 1);
    execute("UPDATE videos SET analysis_status = 'failed' WHERE analysis_status = 'analyzing'", {});
    std::vector<std::string> ids;
    for (const auto& row : rows) ids.push_back(row.front());
    return ids;
}

std::vector<std::string> Database::searchableIds() {
    const auto rows = execute("SELECT id FROM videos WHERE deleted_at IS NULL"
                              " AND analysis_status = 'completed'", {}, 1);
    std::vector<std::string> ids;
    ids.reserve(rows.size());
    for (const auto& row : rows) ids.push_back(row.front());
    return ids;
}

std::map<std::string, std::string> Database::searchableNames(const std::vector<std::string>& ids) {
    std::map<std::string, std::string> names;
    if (ids.empty()) return names;
    std::string sql = "SELECT id, name FROM videos WHERE deleted_at IS NULL"
                      " AND analysis_status = 'completed' AND id IN (?";
    for (std::size_t i = 1; i < ids.size(); ++i) sql += ",?";
    sql += ')';
    for (const auto& row : execute(sql.c_str(), ids, 2)) names.emplace(row[0], row[1]);
    return names;
}

void Database::hide(const std::string& id) {
    execute("UPDATE videos SET deleted_at = UTC_TIMESTAMP(6)"
            " WHERE id = ? AND deleted_at IS NULL", {id});
}

Database::Deletion Database::deletionState(const std::string& id) {
    const auto rows = execute("SELECT storage_deleted_at IS NOT NULL FROM videos"
                              " WHERE id = ?", {id}, 1);
    if (rows.empty()) return Deletion::missing;
    return rows.front().front() == "1" ? Deletion::cleared : Deletion::pending;
}

void Database::confirmDeletion(const std::string& id) {
    execute("UPDATE videos SET storage_deleted_at = UTC_TIMESTAMP(6)"
            " WHERE id = ? AND deleted_at IS NOT NULL AND storage_deleted_at IS NULL", {id});
}

}  // namespace clipsearch
