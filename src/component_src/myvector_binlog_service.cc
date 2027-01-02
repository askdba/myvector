#include "myvector_binlog_service.h"
#include "myvector_log.h"
#include <mysql/mysql.h>
#include <mysql/plugin.h>
#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
#endif
#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#endif
#if defined(__linux__) || defined(__APPLE__)
#include <strings.h>
#endif
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <mysql/service_my_plugin_log.h>
#include <mysql/service_mysql_alloc.h>
#include <mysql/service_plugin_registry.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <iterator>
#include <fcntl.h>
#include <fstream>
#include <list>
#include <sys/stat.h>
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "my_inttypes.h"
#include "my_thread.h"
#include "myvector.h"
#include "myvector_innodb_store.h"
#include "myvectorutils.h"
#if MYSQL_VERSION_ID >= 80400
#include "mysql/binlog/event/binlog_event.h"
// MySQL 8.4+ headers declare namespace [[deprecated]] binary_log {} in event_reader.h.
// We cannot redeclare it as an alias. Use mysql::binlog::event:: directly below.
#else
#include "binlog_event.h"
#endif

#if defined(__GNUC__) || defined(__clang__)
#define MYVECTOR_DIAGNOSTIC_PUSH _Pragma("GCC diagnostic push")
#define MYVECTOR_DIAGNOSTIC_POP _Pragma("GCC diagnostic pop")
#define MYVECTOR_IGNORE_DEPRECATED_DECLARATIONS                                \
    _Pragma("GCC diagnostic ignored \"-Wdeprecated-declarations\"")
#else
#define MYVECTOR_DIAGNOSTIC_PUSH
#define MYVECTOR_DIAGNOSTIC_POP
#define MYVECTOR_IGNORE_DEPRECATED_DECLARATIONS
#endif

// Configuration and paths: defined in myvector_plugin.cc (plugin build) or myvector_component_config.cc (component build).
extern char* myvector_index_dir;
extern char* myvector_config_file;
extern long myvector_feature_level;
extern long myvector_index_bg_threads;

void myvector_table_op(const std::string& dbname,
                       const std::string& tbname,
                       const std::string& cname,
                       KeyTypeInteger pkid,
                       std::vector<unsigned char>& vec,
                       const std::string& binlogfile,
                       const size_t& pos,
                       bool isDelete = false,
                       const MyVectorGtid* gtid = nullptr,
                       bool replay = false);
std::string myvector_find_earliest_binlog_file();
bool myvector_find_earliest_checkpoint(std::string& binlogfile, size_t& binlogpos);
bool isAfter(const std::string& binlogfile2, const size_t binlogpos2,
             const std::string& binlogfile1, const size_t binlogpos1);

typedef struct {
    std::string dbName_;
    std::string tableName_;
    std::string columnName_;
    std::vector<unsigned char> vec_;
    unsigned int veclen_;  // bytes
    KeyTypeInteger pkid_;
    std::string binlogFile_;
    size_t binlogPos_;
    bool delete_ = false;  // remove pkid_ from the index (online DELETE/UPDATE)
    /// the transaction the row change belongs to, if its GTID was read; an
    /// index stored in InnoDB skips transactions it already includes
    std::shared_ptr<const MyVectorGtid> gtid_;
    /// read a second time, after the stream was started again for a
    /// follower's catch-up: only indexes that go by GTID look at it
    bool replay_ = false;
} VectorIndexUpdateItem;

typedef struct {
    std::string vectorColumn;
    int idColumnPosition;
    int vecColumnPosition;
    /// set from g_registrationGen each time the column is (re-)registered, so the
    /// DROP cleanup can tell a stale registration from one added after it looked
    uint64_t generation = 0;
} VectorIndexColumnInfo;

static std::atomic<uint64_t> g_registrationGen{0};

/* Table ID in binlog is 6 bytes little-endian; use uint64_t for safe storage. */
static uint64_t read_table_id_6(const unsigned char* buf) {
    uint64_t id = 0;
    memcpy(&id, buf, 6);
    return id;
}

class EventsQ {
public:
    void enqueue(VectorIndexUpdateItem* item) {
        std::lock_guard lk(m_);
        items_.push_back(item);
        cv_.notify_one();
    }
    VectorIndexUpdateItem* dequeue() {
        std::unique_lock lk(m_);
        cv_.wait(lk, [this] { return !items_.empty() || shutting_down_; });
        if (shutting_down_ && items_.empty())
            return nullptr;  // shutdown signal for consumers
        VectorIndexUpdateItem* next = items_.front();
        items_.pop_front();
        in_flight_++;  // track item in-flight until mark_processed()
        return next;
    }
    /** Non-blocking dequeue: returns an item if available, nullptr if empty. */
    VectorIndexUpdateItem* try_dequeue() {
        std::lock_guard lk(m_);
        if (items_.empty())
            return nullptr;
        VectorIndexUpdateItem* next = items_.front();
        items_.pop_front();
        in_flight_++;
        return next;
    }
    /** Call after an item returned by dequeue/try_dequeue has been processed. */
    void mark_processed() {
        std::lock_guard lk(m_);
        if (--in_flight_ == 0 && items_.empty())
            cv_.notify_all();  // wake wait_until_empty()
    }
    /** Block until the queue is empty AND all dequeued items are processed. */
    void wait_until_empty() {
        std::unique_lock lk(m_);
        cv_.wait(lk, [this] { return items_.empty() && in_flight_ == 0; });
    }
    void request_shutdown() {
        std::lock_guard lk(m_);
        shutting_down_ = true;
        cv_.notify_all();
    }
    /** Reset shutdown flag for restart (e.g. component reinstall). */
    void clear_shutdown() {
        std::lock_guard lk(m_);
        shutting_down_ = false;
    }
    bool empty() {
        std::lock_guard lk(m_);
        return items_.empty();
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    std::list<VectorIndexUpdateItem*> items_;
    int in_flight_ = 0;
    bool shutting_down_ = false;
};

/* One queue per worker thread. A key always goes to the same queue, so the
 * changes to one row are applied in binlog order: a DELETE and a re-INSERT of
 * the same key must not be applied by two workers in the opposite order (#188).
 */
class ShardedEventsQ {
public:
    /* Called by the binlog thread before it starts the workers. */
    void resize(size_t n) {
        std::lock_guard lk(m_);
        if (n < 1)
            n = 1;
        if (shards_.size() == n)
            return;
        shards_.clear();
        for (size_t i = 0; i < n; i++)
            shards_.push_back(std::make_unique<EventsQ>());
    }
    EventsQ& shard(size_t i) {
        std::lock_guard lk(m_);
        return *shards_[i % shards_.size()];
    }
    void enqueue(VectorIndexUpdateItem* item) {
        std::lock_guard lk(m_);
        shards_[item->pkid_ % shards_.size()]->enqueue(item);
    }
    void wait_until_empty() {
        /* Not under m_: a worker that has not fetched its shard yet (shard()
         * takes m_) could never drain it. The shards live as long as the
         * queue; resize() runs before the workers start. */
        std::vector<EventsQ*> qs;
        {
            std::lock_guard lk(m_);
            for (auto& q : shards_)
                qs.push_back(q.get());
        }
        for (EventsQ* q : qs)
            q->wait_until_empty();
    }
    void request_shutdown() {
        std::lock_guard lk(m_);
        for (auto& q : shards_)
            q->request_shutdown();
    }
    void clear_shutdown() {
        std::lock_guard lk(m_);
        for (auto& q : shards_)
            q->clear_shutdown();
    }

private:
    std::mutex m_;
    std::vector<std::unique_ptr<EventsQ>> shards_ = [] {
        std::vector<std::unique_ptr<EventsQ>> v;
        v.push_back(std::make_unique<EventsQ>());
        return v;
    }();
};

static ShardedEventsQ gqueue_;

std::mutex binlog_stream_mutex_;
// Keyed by "db.table"; value is a list of all vector columns on that table.
// Using a vector so tables with multiple vector columns are fully tracked.
std::map<std::string, std::vector<VectorIndexColumnInfo>> g_OnlineVectorIndexes;
// Tables confirmed to have no online MYVECTOR columns (avoids repeated IS queries).
// Only accessed from the binlog event-loop thread; no mutex needed.
static std::set<std::string> g_NonOnlineTables;
std::string currentBinlogFile = "";
size_t currentBinlogPos = 0;

/* Connection settings, as one read of the config file gave them. There is no
 * global copy: whoever needs a connection reads the file (readConfigFile) into
 * its own ConnConfig, so that a file that has been removed, or is refused for
 * its owner or mode, leaves nothing behind to connect with (#380). The binlog
 * listener keeps the one it started with (MyVectorBinlogServiceImpl::conn_).
 * Consider loading from a secrets manager or environment variables with minimal
 * lifetime for production deployments. */
namespace {
struct ConnConfig {
    std::string user_id;
    std::string password;
    std::string socket;
    std::string host;
    std::string port;
};
/** Configurable binlog server_id for mysql_binlog_open; avoids collision with MySQL server/replica IDs. */
static uint32_t g_binlog_server_id = 0;
/** Seconds between checkpoints of online indexes stored in InnoDB (RFC-005 D3):
 * myvector_checkpoint_interval in the config file. */
static const int kDefaultCheckpointIntervalSec = 300;
static std::atomic<int> g_checkpoint_interval_sec{kDefaultCheckpointIntervalSec};
/** The chunk-size settings as the config file gave them (may be empty).
 * readConfigFile() runs on several threads (the listener, sessions that build
 * or validate an index), so they are written and read under g_cfg_chunk_mutex. */
static std::mutex g_cfg_chunk_mutex;
static std::string g_cfg_vec_chunk, g_cfg_lnk_chunk;
/* Replicated mode (RFC-005 4.10), likewise applied at component start only:
 * myvector_index_replication and myvector_follower_wait_timeout as read. */
/* myvector_migration_retain_seconds: one day; at most ten years. */
static const long long kDefaultMigrationRetainSeconds = 86400;
static const long long kMaxMigrationRetainSeconds = 315360000;
static std::string g_cfg_replication, g_cfg_follower_wait, g_cfg_migration_retain;
static std::atomic<int> g_follower_wait_timeout_sec{kDefaultFollowerWaitTimeoutSec};

/** Compute a deterministic binlog server_id from hostname + PID when not configured. */
static uint32_t compute_binlog_server_id_fallback() {
    uint32_t seed;
#if defined(_WIN32)
    seed = static_cast<uint32_t>(GetCurrentProcessId()) * 1103515245u + 12345u;
#else
    char hostname[256] = {0};
    if (gethostname(hostname, sizeof(hostname) - 1) != 0)
        hostname[0] = '\0';
    std::string seed_str = std::string(hostname) + std::to_string(static_cast<long>(getpid()));
    seed = static_cast<uint32_t>(std::hash<std::string>{}(seed_str) & 0x7FFFFFFFu);
#endif
    return (seed == 0) ? 1u : seed;
}

/** Zero a string's contents to avoid leaving credentials in memory.
 * Uses platform-safe APIs so the compiler cannot optimize away the clear. */
static void secure_zero_string(std::string& s) {
    if (s.empty())
        return;
#if defined(_WIN32)
    SecureZeroMemory(&s[0], s.size());
#elif defined(__linux__)
    explicit_bzero(&s[0], s.size());
#elif defined(__APPLE__)
    bzero(&s[0], s.size());
#else
    volatile char* p = const_cast<char*>(s.data());
    for (size_t i = 0; i < s.size(); i++)
        p[i] = '\0';
#endif
}

struct BinlogState {
    std::string server_uuid;
    std::string binlog_file;
    size_t binlog_pos = 0;
    /// the transactions before (binlog_file, binlog_pos), if they were known
    /// when the state was saved (RFC-005 Phase 1b)
    bool has_gtids = false;
    std::string gtids;
};

const char* kBinlogStateFileName = "binlog_state.json";

std::string binlog_state_path() {
    if (!myvector_index_dir || !strlen(myvector_index_dir))
        return std::string(kBinlogStateFileName);
    std::string base(myvector_index_dir);
    if (base.back() != '/')
        base.push_back('/');
    return base + kBinlogStateFileName;
}

bool extract_json_string(const std::string& json,
                         const char* key,
                         std::string* value) {
    if (!value)
        return false;
    std::string needle = std::string("\"") + key + "\"";
    size_t key_pos = json.find(needle);
    if (key_pos == std::string::npos)
        return false;
    size_t colon = json.find(':', key_pos + needle.size());
    if (colon == std::string::npos)
        return false;
    size_t first_quote = json.find('"', colon + 1);
    if (first_quote == std::string::npos)
        return false;
    std::string out;
    out.reserve(64);
    bool found_close = false;
    for (size_t i = first_quote + 1; i < json.size(); i++) {
        char c = json[i];
        if (c == '"') {
            found_close = true;
            break;
        }
        if (c == '\\' && i + 1 < json.size()) {
            switch (json[i + 1]) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                default: out += json[i + 1]; break;
            }
            i++;
            continue;
        }
        out += c;
    }
    if (!found_close)
        return false;
    *value = out;
    return true;
}

/* Escape MySQL identifier for use inside backticks: wrap in backticks and double internal backticks. */
static size_t escape_identifier(char* out, size_t out_size, const char* id) {
    if (!out || out_size == 0 || !id)
        return 0;
    if (out_size < 3)
        return 0;  /* need space for `, `, and NUL */
    size_t j = 0;
    out[j++] = '`';
    for (; *id && j < out_size - 2; id++) {
        if (*id == '`') {
            if (j + 2 > out_size - 2)  /* need room for `` + closing ` + NUL */
                break;
            out[j++] = '`';
            out[j++] = '`';
        } else {
            out[j++] = *id;
        }
    }
    out[j++] = '`';
    out[j] = '\0';
    return j;
}

bool extract_json_number(const std::string& json,
                         const char* key,
                         size_t* value) {
    if (!value)
        return false;
    std::string needle = std::string("\"") + key + "\"";
    size_t key_pos = json.find(needle);
    if (key_pos == std::string::npos)
        return false;
    size_t colon = json.find(':', key_pos + needle.size());
    if (colon == std::string::npos)
        return false;
    size_t start = json.find_first_of("-0123456789", colon + 1);
    if (start == std::string::npos)
        return false;
    bool has_minus = (json[start] == '-');
    size_t digit_start = start + (has_minus ? 1 : 0);
    if (digit_start >= json.size())
        return false;
    size_t end = json.find_first_not_of("0123456789", digit_start);
    std::string number = json.substr(start, end - start);
    if (number.empty() || (has_minus && number.size() == 1))
        return false;
    try {
        long long parsed = std::stoll(number);
        if (parsed < 0)
            return false;
        *value = static_cast<size_t>(parsed);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string EscapeJsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

bool load_binlog_state(BinlogState* state) {
    if (!state)
        return false;
    std::ifstream file(binlog_state_path());
    if (!file.is_open())
        return false;
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string json = buffer.str();
    if (json.empty())
        return false;
    if (!extract_json_string(json, "server_uuid", &state->server_uuid))
        return false;
    if (!extract_json_string(json, "binlog_file", &state->binlog_file))
        return false;
    if (!extract_json_number(json, "binlog_pos", &state->binlog_pos))
        return false;
    state->has_gtids = extract_json_string(json, "gtids", &state->gtids);
    return true;
}

bool persist_binlog_state(const BinlogState& state) {
    std::string path = binlog_state_path();
    std::string tmp_path = path + ".tmp";
    std::ofstream out(tmp_path, std::ios::trunc);
    if (!out.is_open())
        return false;
    out << "{"
        << "\"server_uuid\":\"" << EscapeJsonString(state.server_uuid) << "\","
        << "\"binlog_file\":\"" << EscapeJsonString(state.binlog_file) << "\","
        << "\"binlog_pos\":" << state.binlog_pos;
    if (state.has_gtids)
        out << ",\"gtids\":\"" << EscapeJsonString(state.gtids) << "\"";
    out << "}";
    out.flush();
    if (!out || out.fail()) {
        out.close();
        std::remove(tmp_path.c_str());
        return false;
    }
    out.close();
    if (out.fail()) {
        std::remove(tmp_path.c_str());
        return false;
    }
#if defined(_WIN32)
    {
        int fd = _open(tmp_path.c_str(), _O_RDONLY);
        if (fd >= 0) {
            _commit(fd);
            _close(fd);
        }
    }
#else
    {
        int fd = open(tmp_path.c_str(), O_RDONLY);
        if (fd >= 0) {
            fsync(fd);
            close(fd);
        }
    }
#endif
    if (std::rename(tmp_path.c_str(), path.c_str()) != 0)
        return false;
    return true;
}

bool fetch_server_uuid(MYSQL* mysql, std::string* server_uuid) {
    if (!mysql || !server_uuid)
        return false;
    const char* query = "SELECT @@server_uuid";
    if (mysql_real_query(mysql, query, strlen(query)))
        return false;
    MYSQL_RES* result = mysql_store_result(mysql);
    if (!result)
        return false;
    MYSQL_ROW row = mysql_fetch_row(result);
    bool ok = row && row[0];
    if (ok)
        *server_uuid = row[0];
    mysql_free_result(result);
    return ok;
}

/* A global system variable's value, as text. */
bool fetch_global(MYSQL* mysql, const char* name, std::string* out) {
    const std::string q = std::string("SELECT @@GLOBAL.") + name;
    if (mysql_real_query(mysql, q.c_str(), q.length()) != 0)
        return false;
    MYSQL_RES* res = mysql_store_result(mysql);
    if (!res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res);
    const bool ok = row != nullptr && row[0] != nullptr;
    if (ok)
        *out = row[0];
    mysql_free_result(res);
    return ok;
}

/* gtid_purged: transactions this server has executed that are in none of its
 * binary log files. */
bool fetch_purged_gtids(MYSQL* mysql, MyVectorGtidSet* out) {
    const char* q = "SELECT @@GLOBAL.gtid_purged";
    MYSQL_RES* result = nullptr;
    if (mysql_real_query(mysql, q, strlen(q)) || !(result = mysql_store_result(mysql))) {
        fprintf(stderr, "MyVector: %s failed: %s\n", q, mysql_error(mysql));
        return false;
    }
    MYSQL_ROW row = mysql_fetch_row(result);
    bool ok = row != nullptr && out->parse(row[0] ? row[0] : "");
    mysql_free_result(result);
    return ok;
}

/* The set of transactions that precede `file`: the Info of its Previous_gtids
 * event (the second event of every binlog file), plus gtid_purged. The second
 * part matters on a server that starts without its source's binary logs (a
 * clone, a restore): its first binlog file has an empty Previous_gtids, yet
 * every purged transaction came before it and is in no file here. Without
 * them, an index whose stored set lacks some of those transactions would be
 * told it can resume from that file, and would silently miss them. Needs
 * REPLICATION SLAVE, which reading the binlog needs anyway. */
bool fetch_previous_gtids(MYSQL* mysql, const std::string& file, MyVectorGtidSet* out) {
    std::string esc(file.size() * 2 + 1, '\0');
    unsigned long n =
        mysql_real_escape_string_quote(mysql, &esc[0], file.data(), file.size(), '\'');
    if (n == (unsigned long)-1 || n > file.size() * 2) {
        fprintf(stderr, "MyVector: binlog file name could not be escaped.\n");
        return false;
    }
    esc.resize(n);
    std::string q = "SHOW BINLOG EVENTS IN '" + esc + "' LIMIT 2";
    MYSQL_RES* result = nullptr;
    if (mysql_real_query(mysql, q.data(), q.size()) ||
        !(result = mysql_store_result(mysql))) {
        fprintf(stderr, "MyVector: %s failed: %s\n", q.c_str(), mysql_error(mysql));
        return false;
    }
    bool ok = false;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result))) {
        // Log_name, Pos, Event_type, Server_id, End_log_pos, Info
        if (mysql_num_fields(result) >= 6 && row[2] &&
            !strcasecmp(row[2], "Previous_gtids"))
            ok = out->parse(row[5] ? row[5] : "");
    }
    mysql_free_result(result);
    if (!ok)
        return false;
    MyVectorGtidSet purged;
    if (!fetch_purged_gtids(mysql, &purged))
        return false;
    out->unionWith(purged);
    return true;
}

/* The server's binary log files, oldest first. Needs REPLICATION CLIENT. */
bool fetch_binary_logs(MYSQL* mysql, std::vector<std::string>* files) {
    const char* q = "SHOW BINARY LOGS";
    MYSQL_RES* result = nullptr;
    if (mysql_real_query(mysql, q, strlen(q)) || !(result = mysql_store_result(mysql))) {
        fprintf(stderr, "MyVector: %s failed: %s\n", q, mysql_error(mysql));
        return false;
    }
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result)))
        if (row[0])
            files->push_back(row[0]);
    mysql_free_result(result);
    return true;
}

} // namespace

// ... (rest of the helper functions like parseTableMapEvent, parseRowsEvent, parseRotateEvent, readConfigFile, GetBaseTableColumnPositions, OpenAllOnlineVectorIndexes, BuildMyVectorIndexSQL, myvector_checkpoint_index, FlushOnlineVectorIndexes)

#define EVENT_HEADER_LENGTH 19

typedef struct {
    uint64_t tableId;
    std::string dbName;
    std::string tableName;
    unsigned int nColumns;
    std::vector<unsigned char> columnTypes;
    std::vector<int> columnMetadata;
    std::vector<unsigned char> columnUnsigned;  // 1 = UNSIGNED; empty if unknown (#204)
} TableMapEvent;

// Forward declarations for functions defined later in this file that are
// needed by discoverOnlineColumns.
static bool readConfigFile(const char* config_file, ConnConfig* conn, std::string* why);
void GetBaseTableColumnPositions(MYSQL* hnd, const char* db, const char* table,
                                  const char* idcol, const char* veccol,
                                  int& idcolpos, int& veccolpos);

// Extract db and table name from a TABLE_MAP_EVENT buffer without touching
// g_OnlineVectorIndexes. Used for pre-event lazy discovery.
static bool peek_table_name(const unsigned char* event_buf, unsigned int event_len,
                             std::string& dbName, std::string& tableName) {
    unsigned int index = EVENT_HEADER_LENGTH;
    if (index + 6 > event_len) return false;
    index += 6;   // table_id
    index += 2;   // flags
    if (index + 1 > event_len) return false;
    unsigned int dbLen = (unsigned int)event_buf[index++];
    if (index + dbLen + 1 > event_len) return false;
    dbName = std::string((const char*)&event_buf[index], dbLen);
    index += dbLen + 1;
    if (index + 1 > event_len) return false;
    unsigned int tbLen = (unsigned int)event_buf[index++];
    if (index + tbLen + 1 > event_len) return false;
    tableName = std::string((const char*)&event_buf[index], tbLen);
    return true;
}

// Extract the default database and the statement text from a QUERY_EVENT.
// Layout after the common header: thread_id(4) exec_time(4) db_len(1)
// error_code(2) status_vars_len(2), the status variables, the database name and
// a NUL, then the statement up to the end of the event (minus a CRC32 trailer).
static bool parse_query_event(const unsigned char* event_buf, unsigned long event_len,
                              bool hasChecksum, std::string& db, std::string& query) {
    unsigned long index = EVENT_HEADER_LENGTH;
    unsigned long end = hasChecksum ? event_len - 4 : event_len;
    if (end < index + 13 || end > event_len)
        return false;
    unsigned int dbLen = event_buf[index + 8];
    unsigned int statusLen = event_buf[index + 11] | (event_buf[index + 12] << 8);
    index += 13;
    if (index + statusLen + dbLen + 1 > end)
        return false;
    index += statusLen;
    db.assign((const char*)&event_buf[index], dbLen);
    index += dbLen + 1;  // skip the NUL after the database name
    query.assign((const char*)&event_buf[index], end - index);
    return true;
}

namespace {
// A minimal tokenizer for the DROP statements the server writes to the binlog:
// "DROP TABLE [IF EXISTS] `t`[, `db`.`t2`] /* generated by server */" and the
// user's own "DROP {DATABASE|SCHEMA} [IF EXISTS] name". Anything else -- or
// anything it can't read -- is not a drop: the caller then keeps every index.
struct SqlScanner {
    const std::string& q;
    size_t i = 0;
    explicit SqlScanner(const std::string& s) : q(s) {}
    void skipSpace() {
        for (;;) {
            while (i < q.size() && isspace((unsigned char)q[i])) i++;
            if (q.compare(i, 2, "/*") == 0) {
                size_t e = q.find("*/", i + 2);
                i = (e == std::string::npos) ? q.size() : e + 2;
            } else if (q.compare(i, 1, "#") == 0 || q.compare(i, 3, "-- ") == 0) {
                size_t e = q.find('\n', i);
                i = (e == std::string::npos) ? q.size() : e + 1;
            } else {
                return;
            }
        }
    }
    // A keyword, upper-cased; "" if the next token isn't a bare word.
    std::string word() {
        skipSpace();
        size_t b = i;
        while (i < q.size() && (isalpha((unsigned char)q[i]) || q[i] == '_')) i++;
        std::string w = q.substr(b, i - b);
        for (auto& c : w) c = (char)toupper((unsigned char)c);
        return w;
    }
    bool accept(const char* kw) {
        size_t save = i;
        if (word() == kw) return true;
        i = save;
        return false;
    }
    bool acceptChar(char c) {
        skipSpace();
        if (i < q.size() && q[i] == c) { i++; return true; }
        return false;
    }
    // An identifier: `back``quoted`, "double""quoted" (ANSI_QUOTES; without it
    // a double-quoted name is a syntax error, so it can't be a logged DROP), or
    // bare [A-Za-z0-9_$] and non-ASCII bytes. A doubled quote is a literal one.
    bool ident(std::string& out) {
        skipSpace();
        out.clear();
        if (i < q.size() && (q[i] == '`' || q[i] == '"')) {
            const char quote = q[i];
            for (i++; i < q.size(); i++) {
                if (q[i] == quote) {
                    if (i + 1 < q.size() && q[i + 1] == quote) { out += quote; i++; }
                    else { i++; return !out.empty(); }
                } else {
                    out += q[i];
                }
            }
            return false;  // unterminated
        }
        while (i < q.size() && (isalnum((unsigned char)q[i]) || q[i] == '_' ||
                                q[i] == '$' || (unsigned char)q[i] >= 0x80))
            out += q[i++];
        return !out.empty();
    }
};
}  // namespace

// Parse a binlogged DROP TABLE / DROP DATABASE. Each result is (db, table), with
// table empty for a whole database. Unqualified tables use defaultDb.
static bool parse_drop_statement(const std::string& defaultDb, const std::string& query,
                                 std::vector<std::pair<std::string, std::string>>& out) {
    out.clear();
    SqlScanner sc(query);
    if (!sc.accept("DROP"))
        return false;
    if (sc.accept("DATABASE") || sc.accept("SCHEMA")) {
        if (sc.accept("IF") && !sc.accept("EXISTS"))
            return false;
        std::string db;
        if (!sc.ident(db))
            return false;
        out.emplace_back(db, "");
        return true;
    }
    if (!sc.accept("TABLE"))  // also rules out DROP TEMPORARY TABLE, DROP INDEX, ...
        return false;
    if (sc.accept("IF") && !sc.accept("EXISTS"))
        return false;
    do {
        std::string a, b;
        if (!sc.ident(a))
            return false;
        if (sc.acceptChar('.')) {
            if (!sc.ident(b))
                return false;
            out.emplace_back(a, b);
        } else if (!defaultDb.empty()) {
            out.emplace_back(defaultDb, a);
        }
    } while (sc.acceptChar(','));
    return !out.empty();
}

// Query INFORMATION_SCHEMA to find online MYVECTOR columns for a newly-seen table.
// Opens its own transient connection so it can be called outside binlog_stream_mutex_.
// Returns one VectorIndexColumnInfo per online vector column; empty on error/none found.
static std::vector<VectorIndexColumnInfo>
discoverOnlineColumns(const std::string& dbName, const std::string& tableName) {
    std::vector<VectorIndexColumnInfo> result;
    ConnConfig cfg;
    std::string why;
    if (!readConfigFile(myvector_config_file, &cfg, &why)) {
        /* Nothing to connect with: the settings of an earlier read are not
         * kept (#380). */
        fprintf(stderr,
                "MyVector: the columns of %s.%s cannot be looked up for online "
                "index updates: %s.\n",
                dbName.c_str(), tableName.c_str(), why.c_str());
        return result;
    }

    MYSQL mysql;
    if (!mysql_init(&mysql)) {
        secure_zero_string(cfg.password);
        return result;
    }

    {
        int port = cfg.port.length() ? atoi(cfg.port.c_str()) : 0;
        bool ok = mysql_real_connect(&mysql, cfg.host.c_str(), cfg.user_id.c_str(),
                                     cfg.password.c_str(), nullptr, port,
                                     cfg.socket.c_str(),
                                     CLIENT_IGNORE_SIGPIPE) != nullptr;
        secure_zero_string(cfg.password);
        if (!ok) {
            mysql_close(&mysql);
            return result;
        }
    }

    char esc_db[512], esc_tbl[512];
    mysql_real_escape_string(&mysql, esc_db, dbName.c_str(),
                             (unsigned long)dbName.size());
    mysql_real_escape_string(&mysql, esc_tbl, tableName.c_str(),
                             (unsigned long)tableName.size());

    char q[1024];
    snprintf(q, sizeof(q),
             "SELECT COLUMN_NAME, COLUMN_COMMENT"
             " FROM INFORMATION_SCHEMA.COLUMNS"
             " WHERE TABLE_SCHEMA='%s' AND TABLE_NAME='%s'"
             " AND COLUMN_COMMENT LIKE 'MYVECTOR%%'",
             esc_db, esc_tbl);

    if (!mysql_real_query(&mysql, q, strlen(q))) {
        MYSQL_RES* res = mysql_store_result(&mysql);
        if (res) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(res))) {
                if (!row[0] || !row[1]) continue;
                const char* col     = row[0];
                const char* info_str = row[1];
                MyVectorOptions vo(info_str);
                if (!vo.isValid()) continue;
                std::string online = vo.getOption("online");
                if (online != "Y" && online != "y") continue;
                std::string idcol = vo.getOption("idcol");
                if (idcol.empty()) continue;
                int idcolpos = 0, veccolpos = 0;
                GetBaseTableColumnPositions(&mysql, dbName.c_str(),
                                            tableName.c_str(),
                                            idcol.c_str(), col,
                                            idcolpos, veccolpos);
                if (idcolpos == 0 || veccolpos == 0) continue;
                result.push_back(VectorIndexColumnInfo{col, idcolpos, veccolpos});
            }
            mysql_free_result(res);
        }
    }
    mysql_close(&mysql);
    return result;
}

static bool hasCrc32Trailer(const unsigned char* buf, unsigned long len);

/* Column types that carry a bit in the table map's SIGNEDNESS field: MySQL's
 * has_signedess_information_type() (sql/field_common_properties.h), YEAR
 * included. */
static bool hasSignednessBit(unsigned char t) {
    switch (t) {
        case MYSQL_TYPE_TINY:
        case MYSQL_TYPE_SHORT:
        case MYSQL_TYPE_INT24:
        case MYSQL_TYPE_LONG:
        case MYSQL_TYPE_LONGLONG:
        case MYSQL_TYPE_YEAR:
        case MYSQL_TYPE_FLOAT:
        case MYSQL_TYPE_DOUBLE:
        case MYSQL_TYPE_DECIMAL:
        case MYSQL_TYPE_NEWDECIMAL:
            return true;
        default:
            return false;
    }
}

/* parseTableMapSignedness - read the SIGNEDNESS field of the table map's
 * optional metadata (MySQL 8.0+, logged with the default
 * binlog_row_metadata=MINIMAL): one bit per column of the types above, most
 * significant bit first, set if the column is UNSIGNED. index is the end of the
 * column metadata. Fills tev.columnUnsigned, or leaves it empty if the field is
 * absent or cannot be read; keys are then zero-extended (#204). */
static void parseTableMapSignedness(const unsigned char* buf,
                                    unsigned int len,
                                    unsigned int index,
                                    TableMapEvent& tev) {
    if (hasCrc32Trailer(buf, len))
        len -= 4;
    index += (tev.nColumns + 7) / 8;  // NULL bitmap
    while (index + 2 <= len) {
        unsigned int type = buf[index++];
        uint64_t flen = buf[index++];  // length-encoded integer
        unsigned int extra = flen == 0xFC ? 2 : flen == 0xFD ? 3 : flen == 0xFE ? 8 : 0;
        if (flen == 0xFB || flen == 0xFF || index + extra > len)
            return;
        if (extra) {
            flen = 0;
            memcpy(&flen, &buf[index], extra);
            index += extra;
        }
        if (flen > len - index)
            return;
        if (type == 1) {  // SIGNEDNESS
            std::vector<unsigned char> isUnsigned(tev.nColumns, 0);
            uint64_t bit = 0;
            for (unsigned int i = 0; i < tev.nColumns; i++) {
                if (!hasSignednessBit(tev.columnTypes[i]))
                    continue;
                if (bit / 8 >= flen)
                    return;  // fewer bits than such columns: not readable
                isUnsigned[i] = (buf[index + bit / 8] >> (7 - bit % 8)) & 1;
                bit++;
            }
            tev.columnUnsigned.swap(isUnsigned);
            return;
        }
        index += (unsigned int)flen;
    }
}

/* parseTableMapEvent - Parse the TableMap binlog event that appears before
 * any *ROWS* event.
 */
void parseTableMapEvent(const unsigned char* event_buf,
                        unsigned int event_len,
                        TableMapEvent& tev) {
    tev = TableMapEvent();

    unsigned int index = EVENT_HEADER_LENGTH;

    if (index + 6 > event_len)
        return;
    tev.tableId = read_table_id_6(&event_buf[index]);
    index += 6;

    index += 2;  // flags

    if (index + 1 > event_len)
        return;
    int dbNameLen = (int)event_buf[index];  // single byte
    index++;
    if (index + dbNameLen + 1 > event_len)
        return;
    tev.dbName = std::string((const char*)&event_buf[index], dbNameLen);
    index += (dbNameLen + 1);               // null

    if (index + 1 > event_len)
        return;
    int tbNameLen = (int)event_buf[index];  // single byte
    index++;
    if (index + tbNameLen + 1 > event_len)
        return;
    tev.tableName = std::string((const char*)&event_buf[index], tbNameLen);
    index += (tbNameLen + 1);

    std::string key = tev.dbName + "." + tev.tableName;
    if (g_OnlineVectorIndexes.find(key) == g_OnlineVectorIndexes.end())
        return;  /// we don't need to parse rest of the metadata

    if (index + 1 > event_len)
        return;
    tev.nColumns = (unsigned int)
        event_buf[index];  // TODO - we support only <= 255 columns
    index++;

    if (index + tev.nColumns > event_len)
        return;
    tev.columnTypes.insert(tev.columnTypes.end(),
                           &event_buf[index],
                           &event_buf[index + tev.nColumns]);
    index += tev.nColumns;
    if (index + 1 > event_len)
        return;
    unsigned int metadatalen = (unsigned int)event_buf[index];
    (void)metadatalen;
    index++;

    for (unsigned int i = 0; i < (unsigned int)tev.nColumns; i++) {
        unsigned int md = 0;
        switch (tev.columnTypes[i]) {
            case MYSQL_TYPE_FLOAT:
            case MYSQL_TYPE_DOUBLE:
            case MYSQL_TYPE_BLOB:
            case MYSQL_TYPE_JSON:
            case MYSQL_TYPE_GEOMETRY:
#if MYSQL_VERSION_ID >= 90000
            case MYSQL_TYPE_VECTOR:
#endif
                if (index + 1 > event_len)
                    return;
                md = (unsigned int)event_buf[index];
                index++;
                break;
            case MYSQL_TYPE_BIT:
            case MYSQL_TYPE_VARCHAR:
            case MYSQL_TYPE_NEWDECIMAL:
                if (index + 2 > event_len)
                    return;
                memcpy(&md, &event_buf[index], 2);
                index += 2;
                break;
            case MYSQL_TYPE_SET:
            case MYSQL_TYPE_ENUM:
            case MYSQL_TYPE_STRING:
                if (index + 2 > event_len)
                    return;
                memcpy(&md, &event_buf[index], 2);
                index += 2;
                break;
            case MYSQL_TYPE_TIME2:
            case MYSQL_TYPE_DATETIME2:
            case MYSQL_TYPE_TIMESTAMP2:
                if (index + 1 > event_len)
                    return;
                md = (unsigned int)event_buf[index];
                index++;
                break;
            default:
                // error_print("unrecognized column type %d",
                // (int)tev.columnTypes[i]);
                // TODO: Replace with component-specific logging
                break;
        }  /// switch
        tev.columnMetadata.push_back(md);
    }  /// for

    parseTableMapSignedness(event_buf, event_len, index, tev);
}

/* The row events the binlog listener applies to online=Y indexes. */
enum class RowsEventKind { kWrite, kUpdate, kDelete };

/* True if the event ends with a CRC32 of the rest of it (the binlog checksum,
 * CRC-32/ISO-HDLC as in zlib). Events read from a binlog file keep the
 * checksum its FORMAT_DESCRIPTION_EVENT declares; checking the value rather
 * than trusting the FDE alone avoids trimming 4 bytes that are data. */
static bool hasCrc32Trailer(const unsigned char* buf, unsigned long len) {
    if (len < EVENT_HEADER_LENGTH + 4)
        return false;
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++)
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            t[n] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned long i = 0; i < len - 4; i++)
        crc = table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    crc ^= 0xFFFFFFFFu;
    uint32_t stored = 0;
    memcpy(&stored, buf + len - 4, 4);
    return crc == stored;
}

/* Key column types the listener reads from row events (#204): any integer,
 * stored little-endian in 1, 2, 3, 4 or 8 bytes. The value is zero-extended to
 * KeyTypeInteger, as the index build converts keys, so both agree on every
 * non-negative INT/BIGINT key (and on BIGINT UNSIGNED). */
static bool isIntegerKeyType(unsigned char t) {
    return t == MYSQL_TYPE_TINY || t == MYSQL_TYPE_SHORT || t == MYSQL_TYPE_INT24 ||
           t == MYSQL_TYPE_LONG || t == MYSQL_TYPE_LONGLONG;
}

/* A readable name for a key column's binlog type, for the skip warning. */
static std::string keyTypeName(unsigned char t) {
    switch (t) {
        case MYSQL_TYPE_FLOAT: return "FLOAT";
        case MYSQL_TYPE_DOUBLE: return "DOUBLE";
        case MYSQL_TYPE_NEWDECIMAL: return "DECIMAL";
        case MYSQL_TYPE_VARCHAR: return "VARCHAR";
        case MYSQL_TYPE_STRING: return "CHAR";
        case MYSQL_TYPE_BLOB: return "BLOB/TEXT";
        default: return "binlog type " + std::to_string((int)t);
    }
}

/* parseRowImage() - parse one row image (NULL bitmap, then the column values)
 * starting at index, and advance index past it. Returns the key column (pos1)
 * and the vector column (pos2); vec is nullptr if the vector column is NULL.
 * Returns false if the event ends inside the image.
 */
static bool parseRowImage(const unsigned char* event_buf,
                          unsigned int event_len,
                          unsigned int& index,
                          const TableMapEvent& tev,
                          unsigned int ncols,
                          unsigned int pos1,
                          unsigned int pos2,
                          KeyTypeInteger& idVal,
                          const unsigned char*& vec,
                          unsigned int& vecsz) {
    idVal = 0;
    vec = nullptr;
    vecsz = 0;

    // NULL bitmap: ceil(ncols/8) bytes. A NULL column has no value bytes.
    unsigned int nulllen = (ncols + 7) >> 3;
    if (index + nulllen > event_len)
        return false;
    const unsigned char* nullbits = &event_buf[index];
    index += nulllen;

    for (unsigned int i = 0; i < ncols; i++) {
        if (nullbits[i >> 3] & (1u << (i & 7)))
            continue;
        if (i >= tev.columnTypes.size() || i >= tev.columnMetadata.size())
            return false;
        const unsigned int md = tev.columnMetadata[i];
        const size_t remaining = event_len - index;
        size_t width = 0;        // value bytes after any length prefix
        unsigned int lenbytes = 0;  // length prefix bytes (variable-length types)
        switch (tev.columnTypes[i]) {
            case MYSQL_TYPE_TINY:
            case MYSQL_TYPE_YEAR:
                width = 1;
                break;
            case MYSQL_TYPE_SHORT:
                width = 2;
                break;
            case MYSQL_TYPE_INT24:
            case MYSQL_TYPE_DATE:
                width = 3;
                break;
            case MYSQL_TYPE_LONG:
            case MYSQL_TYPE_FLOAT:
                width = 4;
                break;
            case MYSQL_TYPE_LONGLONG:
            case MYSQL_TYPE_DOUBLE:
                width = 8;
                break;
            case MYSQL_TYPE_TIME2:  // fractional seconds: (fsp + 1) / 2 bytes
                width = 3 + (md + 1) / 2;
                break;
            case MYSQL_TYPE_DATETIME2:
                width = 5 + (md + 1) / 2;
                break;
            case MYSQL_TYPE_TIMESTAMP2:
                width = 4 + (md + 1) / 2;
                break;
            case MYSQL_TYPE_NEWDECIMAL: {
                // md = precision | scale << 8; 9 digits per 4 bytes.
                static const unsigned int dig2bytes[10] = {0, 1, 1, 2, 2, 3, 3, 4, 4, 4};
                unsigned int precision = md & 0xFF, scale = md >> 8;
                if (scale > precision)
                    return false;
                unsigned int intg = precision - scale;
                width = (intg / 9) * 4 + dig2bytes[intg % 9] + (scale / 9) * 4 +
                        dig2bytes[scale % 9];
                break;
            }
            case MYSQL_TYPE_BIT:  // md = bits | bytes << 8
                width = (md >> 8) + ((md & 0xFF) ? 1 : 0);
                break;
            case MYSQL_TYPE_VARCHAR:  // md = max length in bytes
                lenbytes = md < 256 ? 1 : 2;
                break;
            case MYSQL_TYPE_BLOB:  // TEXT/BLOB/JSON/GEOMETRY: md = length bytes
            case MYSQL_TYPE_JSON:
            case MYSQL_TYPE_GEOMETRY:
                if (md < 1 || md > 4)
                    return false;
                lenbytes = md;
                break;
            case MYSQL_TYPE_STRING: {  // CHAR, ENUM, SET
                unsigned int b0 = md & 0xFF, b1 = md >> 8;
                unsigned int realType = b0, maxLen = b1;
                if ((b0 & 0x30) != 0x30) {  // CHAR longer than 255 bytes
                    maxLen = b1 | (((b0 & 0x30) ^ 0x30) << 4);
                    realType = b0 | 0x30;
                }
                if (realType == MYSQL_TYPE_ENUM || realType == MYSQL_TYPE_SET)
                    width = b1;  // packed value: 1-2 (ENUM) or 1-8 (SET) bytes
                else
                    lenbytes = maxLen > 255 ? 2 : 1;
                break;
            }
#if MYSQL_VERSION_ID >= 90000
            case MYSQL_TYPE_VECTOR:  // a BLOB with a 4-byte length (md = 4)
                if (md < 1 || md > 4)
                    return false;
                lenbytes = md;
                break;
#endif
            default:
                // Unknown width: the rest of the image cannot be located, and a
                // misread key could delete the wrong row. Skip the event.
                return false;
        }
        if (lenbytes) {
            if (remaining < lenbytes)
                return false;
            unsigned int clen = 0;
            memcpy(&clen, &event_buf[index], lenbytes);
            index += lenbytes;
            if (remaining - lenbytes < clen)
                return false;
            if (i == pos2) {  // found vector column
                vec = &event_buf[index];
                vecsz = clen;
            }
            index += clen;
        } else {
            if (remaining < width)
                return false;
            if (i == pos1 && isIntegerKeyType(tev.columnTypes[i])) {
                uint64_t key = 0;  // little-endian (#204)
                memcpy(&key, &event_buf[index], width);
                /* A negative value of a signed key: sign-extend, as the index
                 * build reads keys (atol), so both give the row the same key. */
                if (width < 8 && pos1 < tev.columnUnsigned.size() &&
                    !tev.columnUnsigned[pos1] && ((key >> (8 * width - 1)) & 1))
                    key |= ~uint64_t{0} << (8 * width);
                idVal = (KeyTypeInteger)key;
            }
            index += width;
        }
    }
    return true;
}

/* parseRowsEvent() - turn a WRITE_ROWS, UPDATE_ROWS or DELETE_ROWS (v2) event
 * into index operations for one vector column:
 *   - INSERT: insert the row's vector (rows with a NULL vector are skipped).
 *   - DELETE: delete the row's key.
 *   - UPDATE: if the key or the vector changed, delete the old key and insert
 *     the new row's vector (a key whose vector becomes NULL is only deleted).
 * Expects binlog_row_image=FULL (the default): every column in every image.
 */
void parseRowsEvent(const unsigned char* event_buf,
                    unsigned int event_len,
                    TableMapEvent& tev,
                    unsigned int pos1,
                    unsigned int pos2,
                    const std::string& columnName,
                    const std::string& binlog_file,
                    size_t binlog_pos,
                    RowsEventKind kind,
                    bool maybeChecksum,
                    std::vector<VectorIndexUpdateItem*>& updates) {
    updates.clear();
    if (maybeChecksum && hasCrc32Trailer(event_buf, event_len))
        event_len -= 4;  // CRC32 trailer is not row data

    // @source_binlog_checksum='NONE' is always set before COM_BINLOG_DUMP,
    // so the server sends events without any trailing CRC. Do NOT subtract
    // 4 here — doing so would shorten the buffer and cause row_overflow when
    // a table has multiple wide VARBINARY columns (e.g. mc_test.vec1 + .vec2).
    // table id (6), flags (2), and the 2-byte extra-info length read below
    const unsigned int min_payload = EVENT_HEADER_LENGTH + 6 + 2 + 2;
    if (event_len < min_payload)
        return;

    unsigned int index = EVENT_HEADER_LENGTH;

    (void)read_table_id_6(&event_buf[index]);  // tableId for row/table map matching
    index += 6;
    index += 2;

    unsigned int extrainfo = 0;
    memcpy(&extrainfo, &event_buf[index], 2);
    index += extrainfo;

    // Parse ncols as a MySQL length-encoded integer (single byte when < 0xFB).
    if (index + 1 > event_len)
        return;
    unsigned int ncols;
    uint8_t ncols_first = event_buf[index++];
    if (ncols_first < 0xFB) {
        ncols = ncols_first;
    } else if (ncols_first == 0xFC) {
        if (index + 2 > event_len) return;
        ncols = (unsigned int)event_buf[index] | ((unsigned int)event_buf[index+1] << 8);
        index += 2;
    } else {
        // 3- or 8-byte encoding: unsupported column count, skip event
        myvector_online_skip(tev.dbName, tev.tableName, OnlineSkipReason::kColumnCount,
                             "more than 65535 columns");
        return;
    }
    if (ncols != tev.columnTypes.size() || pos1 >= ncols || pos2 >= ncols) {
        myvector_online_skip(tev.dbName, tev.tableName, OnlineSkipReason::kColumnCount,
                             "the event has " + std::to_string(ncols) +
                                 " columns, the table map " +
                                 std::to_string(tev.columnTypes.size()));
        return;
    }
    // Integer keys of any width are read (#204). For another key type the key
    // could not be read, and a DELETE would remove the wrong row: skip.
    if (!isIntegerKeyType(tev.columnTypes[pos1])) {
        myvector_online_skip(tev.dbName, tev.tableName, OnlineSkipReason::kKeyType,
                             "key column is " + keyTypeName(tev.columnTypes[pos1]) +
                                 "; online=Y needs an integer key");
        return;
    }
    // Columns-present bitmap: ceil(ncols/8) bytes. UPDATE_ROWS has a second one
    // for the after image.
    unsigned int inclen = (ncols + 7) >> 3;
    unsigned int bitmaps = (kind == RowsEventKind::kUpdate) ? 2 : 1;
    if (index + bitmaps * inclen > event_len)
        return;
    // Every column must be in every image (binlog_row_image=FULL). With MINIMAL
    // or NOBLOB some are left out and the NULL bitmap is sized differently, so
    // the images cannot be read with this parser: skip the event.
    for (unsigned int b = 0; b < bitmaps; b++) {
        const unsigned char* present = &event_buf[index + b * inclen];
        for (unsigned int i = 0; i < ncols; i++)
            if (!(present[i >> 3] & (1u << (i & 7)))) {
                myvector_online_skip(tev.dbName, tev.tableName,
                                     OnlineSkipReason::kRowImage,
                                     "a column is missing from the row image");
                return;
            }
    }
    index += bitmaps * inclen;

    auto add = [&](KeyTypeInteger id, const unsigned char* v, unsigned int vsz,
                   bool del) {
        VectorIndexUpdateItem* item = new VectorIndexUpdateItem();
        item->dbName_ = tev.dbName;
        item->tableName_ = tev.tableName;
        item->columnName_ = columnName;
        if (v)
            item->vec_.assign(v, v + vsz);
        item->pkid_ = id;
        item->binlogFile_ = binlog_file;
        item->binlogPos_ = binlog_pos;
        item->delete_ = del;
        updates.push_back(item);
    };

    while (index < event_len) {
        KeyTypeInteger id1 = 0;
        unsigned int sz1 = 0;
        const unsigned char* v1 = nullptr;
        if (!parseRowImage(event_buf, event_len, index, tev, ncols, pos1, pos2,
                           id1, v1, sz1)) {
            myvector_online_skip(tev.dbName, tev.tableName,
                                 OnlineSkipReason::kColumnType,
                                 "a column the listener cannot read");
            /* Unsupported column type, or truncated: apply none of this event
             * rather than act on misread keys. */
            for (auto* it : updates)
                delete it;
            updates.clear();
            return;
        }

        if (kind == RowsEventKind::kWrite) {
            if (v1 && sz1)
                add(id1, v1, sz1, false);
            continue;
        }
        if (kind == RowsEventKind::kDelete) {
            add(id1, nullptr, 0, true);
            continue;
        }

        KeyTypeInteger id2 = 0;
        unsigned int sz2 = 0;
        const unsigned char* v2 = nullptr;
        if (!parseRowImage(event_buf, event_len, index, tev, ncols, pos1, pos2,
                           id2, v2, sz2)) {
            myvector_online_skip(tev.dbName, tev.tableName,
                                 OnlineSkipReason::kColumnType,
                                 "a column the listener cannot read");
            for (auto* it : updates)
                delete it;
            updates.clear();
            return;
        }
        bool hasNew = v2 && sz2;
        bool sameVec = hasNew && v1 && sz1 == sz2 && memcmp(v1, v2, sz1) == 0;
        if (id1 == id2 && sameVec)
            continue;  /* key and vector unchanged: nothing to do */
        add(id1, nullptr, 0, true);
        if (hasNew)
            add(id2, v2, sz2, false);
    }
}

/* parseRotateEvent() : binlog ROTATE event indicates end of current binlog
 * file and start of new binlog file. The offs parameter is to handle quirks
 * in the first ROTATE event.
 */
void parseRotateEvent(const unsigned char* event_buf,
                      unsigned int event_len,
                      std::string& binlogfile,
                      size_t& binlogpos,
                      bool offs) {
    int index = EVENT_HEADER_LENGTH;
    size_t position = 0;

    memcpy(&position, &event_buf[index], sizeof(position));
    binlogpos = position;

    index += sizeof(position);

    std::string filename = std::string((const char*)&event_buf[index],
                                       (event_len - index) - (4 * offs));
    binlogfile = filename;
}

/* readConfigFile - read the config file and give its connection settings in
 * *conn. Returns false, with the reason in *why and *conn empty, if the file
 * is missing, cannot be read, or is refused for its owner or mode: the caller
 * then has nothing to connect with, whatever an earlier read gave (#380). The
 * other settings (checkpoints, chunk sizes, replicated mode) are left as the
 * last successful read set them. */
static bool readConfigFile(const char* config_file, ConnConfig* conn, std::string* why) {
    secure_zero_string(conn->password);
    *conn = ConnConfig();
    if (!config_file || !strlen(config_file)) {
        *why = "no config file is set";
        return false;
    }
    const std::string name(config_file);

    /* Open before stat to avoid TOCTOU race (symlink swap between check and open). */
    int fd = open(config_file, O_RDONLY);
    if (fd < 0) {
        int saved_errno = errno;
        if (saved_errno == ENOENT) {
            /* Not logged: the caller says what it cannot do without it. */
            *why = "the config file " + name + " does not exist";
            return false;
        }
        fprintf(stderr,
                "MyVector: cannot open config file %s (errno %d). "
                "Refusing to load credentials.\n",
                config_file, saved_errno);
        *why = "the config file " + name + " cannot be opened (errno " +
               std::to_string(saved_errno) + ")";
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int saved_errno = errno;
        fprintf(stderr,
                "MyVector: cannot fstat config file %s (errno %d). "
                "Refusing to load credentials.\n",
                config_file, saved_errno);
        close(fd);
        *why = "the config file " + name + " cannot be checked (errno " +
               std::to_string(saved_errno) + ")";
        return false;
    }

    /* Reject group/world access — the file holds plaintext credentials. */
    if ((st.st_mode & 0077) != 0) {
        fprintf(stderr,
                "MyVector: config file %s has insecure permissions "
                "(group or world readable). Set to 0600 or 0400. "
                "Refusing to load credentials.\n",
                config_file);
        close(fd);
        *why = "the config file " + name +
               " is refused: its mode gives access to group or others (set it to "
               "0600 or 0400)";
        return false;
    }

    /* Reject if not owned by the effective process user (skip when root). */
    if (geteuid() != 0 && st.st_uid != geteuid()) {
        fprintf(stderr,
                "MyVector: config file %s is not owned by the MySQL "
                "process user. Refusing to load credentials.\n",
                config_file);
        close(fd);
        *why = "the config file " + name +
               " is refused: it is not owned by the MySQL process user";
        return false;
    }

    const size_t max_size = 65536;
    size_t to_read = (st.st_size > 0 && (size_t)st.st_size < max_size)
                         ? (size_t)st.st_size
                         : (st.st_size > 0 ? max_size : 4096);
    std::string content(to_read + 1, '\0');
    ssize_t n = read(fd, &content[0], to_read);
    int read_errno = errno;
    close(fd);
    if (n < 0) {
        fprintf(stderr,
                "MyVector: cannot read config file %s (errno %d). "
                "Refusing to load credentials.\n",
                config_file, read_errno);
        secure_zero_string(content);
        *why = "the config file " + name + " cannot be read (errno " +
               std::to_string(read_errno) + ")";
        return false;
    }
    content.resize(n > 0 ? (size_t)n : 0);

    /* One option per line, by the plugin's rules (parseConfigFileText): an
     * empty value is an option like any other, and a value may hold any
     * character, ',' and '|' included (#379). The lines used to be joined with
     * commas and parsed as a column's MYVECTOR(...) options, which stopped at
     * the first empty value and split a value at ',' and '|'. */
    MyVectorOptions vo("");
    for (auto& kv : parseConfigFileText(content)) {
        vo.setOption(kv.first, kv.second);
        secure_zero_string(kv.second);
    }
    secure_zero_string(content);

    conn->user_id = vo.getOption("myvector_user_id");
    conn->password = vo.getOption("myvector_user_password");
    conn->socket = vo.getOption("myvector_socket");
    conn->host = vo.getOption("myvector_host");
    conn->port = vo.getOption("myvector_port");

    bool valid = false;
    int configured = vo.getIntOption("myvector_binlog_server_id", 0, &valid);
    g_binlog_server_id = (valid && configured > 0) ? static_cast<uint32_t>(configured)
                                                      : compute_binlog_server_id_fallback();

    valid = false;
    int interval = vo.getIntOption("myvector_checkpoint_interval",
                                   kDefaultCheckpointIntervalSec, &valid);
    if (!valid || interval < 1) {
        if (vo.getOption("myvector_checkpoint_interval").length())
            fprintf(stderr,
                    "MyVector: myvector_checkpoint_interval must be a number of seconds "
                    "(1 or more); using %d.\n",
                    kDefaultCheckpointIntervalSec);
        interval = kDefaultCheckpointIntervalSec;
    }
    g_checkpoint_interval_sec = interval;

    /* RFC-005 D12: how much a checkpoint may copy so that it can be written
     * while online updates continue. */
    {
        std::string text = vo.getOption("myvector_checkpoint_buffer_bytes");
        size_t bytes = kDefaultCheckpointBufferBytes;
        if (!text.empty()) {
            char* end = nullptr;
            errno = 0;
            unsigned long long v = strtoull(text.c_str(), &end, 10);
            bool digits = text.find_first_not_of("0123456789") == std::string::npos;
            if (!digits || errno != 0 || *end != '\0' || v > kMaxCheckpointBufferBytes)
                fprintf(stderr,
                        "MyVector: myvector_checkpoint_buffer_bytes must be a number of "
                        "bytes from 0 to %llu; using %zu.\n",
                        kMaxCheckpointBufferBytes, kDefaultCheckpointBufferBytes);
            else
                bytes = (size_t)v;
        }
        myvector_set_checkpoint_buffer_bytes(bytes);
    }

    /* Chunk sizes of indexes stored in InnoDB (RFC-005 D5): kept as read;
     * applyChunkSettings() applies them, at component start only. */
    std::lock_guard<std::mutex> l(g_cfg_chunk_mutex);
    g_cfg_vec_chunk = vo.getOption("myvector_index_vec_chunk_bytes");
    g_cfg_lnk_chunk = vo.getOption("myvector_index_lnk_chunk_bytes");
    g_cfg_replication = vo.getOption("myvector_index_replication");
    g_cfg_follower_wait = vo.getOption("myvector_follower_wait_timeout");
    g_cfg_migration_retain = vo.getOption("myvector_migration_retain_seconds");
    return true;
}

/* applyChunkSettings - set the chunk-size targets from what the config file
 * said when the component started. readConfigFile() runs again later (for the
 * credentials, when a build or a new table needs a connection); the targets
 * must not change then, or an edited file would take effect without the
 * restart the documentation asks for. */
static void applyChunkSettings() {
    const size_t def_vec = 4u << 20, def_lnk = 256u << 10;
    auto chunk_bytes = [](const char* key, const std::string& text, size_t def) -> size_t {
        if (text.empty())
            return def;
        bool ok = false;
        MyVectorOptions one(std::string("v=") + text);
        long long v = one.getIntOption("v", 0, &ok);
        if (!ok || v < (long long)myvector_store::kMinChunkBytes ||
            v > (long long)myvector_store::kMaxChunkBytes) {
            fprintf(stderr,
                    "MyVector: %s must be a number of bytes from %zu to %zu; using %zu.\n",
                    key, myvector_store::kMinChunkBytes, myvector_store::kMaxChunkBytes, def);
            return def;
        }
        return (size_t)v;
    };
    std::string vec, lnk, replication, wait, retain;
    {
        std::lock_guard<std::mutex> l(g_cfg_chunk_mutex);
        vec = g_cfg_vec_chunk;
        lnk = g_cfg_lnk_chunk;
        replication = g_cfg_replication;
        wait = g_cfg_follower_wait;
        retain = g_cfg_migration_retain;
    }
    myvector_store::set_chunk_targets(
        chunk_bytes("myvector_index_vec_chunk_bytes", vec, def_vec),
        chunk_bytes("myvector_index_lnk_chunk_bytes", lnk, def_lnk));

    /* Replicated mode (RFC-005 4.10). Anything but ON or OFF leaves it off:
     * a server that logs index rows by mistake is the worse error. */
    std::string mode = replication;
    std::transform(mode.begin(), mode.end(), mode.begin(),
                   [](unsigned char c) { return static_cast<char>(toupper(c)); });
    if (!mode.empty() && mode != "ON" && mode != "OFF")
        fprintf(stderr, "MyVector: myvector_index_replication must be ON or OFF; using OFF.\n");
    myvector_store::set_replicated(mode == "ON");
    int wait_sec = kDefaultFollowerWaitTimeoutSec;
    if (!wait.empty()) {
        bool ok = false;
        MyVectorOptions one(std::string("v=") + wait);
        long long v = one.getIntOption("v", 0, &ok);
        if (!ok || v < 1 || v > 86400)
            fprintf(stderr,
                    "MyVector: myvector_follower_wait_timeout must be a number of seconds "
                    "from 1 to 86400; using %d.\n",
                    kDefaultFollowerWaitTimeoutSec);
        else
            wait_sec = (int)v;
    }
    g_follower_wait_timeout_sec = wait_sec;

    /* RFC-005 4.11: how long the copy in InnoDB is kept after a move to
     * files in replicated mode, for the replicas to write their own from.
     * At component start only: a value read later must not end a period
     * that replicas were told of. */
    long long seconds = kDefaultMigrationRetainSeconds;
    if (!retain.empty()) {
        char* end = nullptr;
        errno = 0;
        unsigned long long v = strtoull(retain.c_str(), &end, 10);
        bool digits = retain.find_first_not_of("0123456789") == std::string::npos;
        if (!digits || errno != 0 || *end != '\0' ||
            v > (unsigned long long)kMaxMigrationRetainSeconds)
            fprintf(stderr,
                    "MyVector: myvector_migration_retain_seconds must be a number of "
                    "seconds from 0 to %lld; using %lld.\n",
                    kMaxMigrationRetainSeconds, kDefaultMigrationRetainSeconds);
        else
            seconds = (long long)v;
    }
    myvector_set_migration_retain_seconds(seconds);
}

/* GetBaseTableColumnPositions() - Get the column ordinal positions of the
 * "id" column and the "vector" column. e.g :-
 * CREATE TABLE books
 * (
 *   bookid   int   primary key,
 *   title    varchar(512),
 *   author   varchar(200),
 *   bvector  MYVECTOR(dim=1024,....)
 * );
 * This function will return "1" and "4" idcolpos & veccolpos resp.
 * The ordinal positions are needed to parse the binlog row events. The
 * positions are got from the information_schema.columns dictionary table.
 */
void GetBaseTableColumnPositions(MYSQL* hnd,
                                 const char* db,
                                 const char* table,
                                 const char* idcol,
                                 const char* veccol,
                                 int& idcolpos,
                                 int& veccolpos) {
    static const char* q =
        "select column_name, ordinal_position from "
        "information_schema.columns where table_schema='%s' "
        "and table_name='%s' and "
        "(column_name='%s' or column_name='%s');";
    char buff[MYVECTOR_BUFF_SIZE];
    /* Escaped identifiers: max expansion 2*len+1; 256 suffices for 64-char identifiers. */
    char esc_db[256], esc_table[256], esc_idcol[256], esc_veccol[256];
    size_t len_db = db ? strlen(db) : 0;
    size_t len_table = table ? strlen(table) : 0;
    size_t len_idcol = idcol ? strlen(idcol) : 0;
    size_t len_veccol = veccol ? strlen(veccol) : 0;

    idcolpos = veccolpos = 0;

    if (!hnd || !db || !table || !idcol || !veccol)
        return;
    if (len_db >= sizeof(esc_db) / 2 || len_table >= sizeof(esc_table) / 2 ||
        len_idcol >= sizeof(esc_idcol) / 2 || len_veccol >= sizeof(esc_veccol) / 2)
        return;

    unsigned long elen_db = mysql_real_escape_string(hnd, esc_db, db, (unsigned long)len_db);
    unsigned long elen_table = mysql_real_escape_string(hnd, esc_table, table, (unsigned long)len_table);
    unsigned long elen_idcol = mysql_real_escape_string(hnd, esc_idcol, idcol, (unsigned long)len_idcol);
    unsigned long elen_veccol = mysql_real_escape_string(hnd, esc_veccol, veccol, (unsigned long)len_veccol);
    esc_db[elen_db] = '\0';
    esc_table[elen_table] = '\0';
    esc_idcol[elen_idcol] = '\0';
    esc_veccol[elen_veccol] = '\0';

    int n = snprintf(buff, sizeof(buff), q, esc_db, esc_table, esc_idcol, esc_veccol);
    if (n < 0 || (size_t)n >= sizeof(buff))
        return;

    if (mysql_real_query(hnd, buff, strlen(buff))) {
        fprintf(stderr, "GetBaseTableColumnPositions query failed: %s\n", mysql_error(hnd));
        return;
    }

    MYSQL_RES* result = mysql_store_result(hnd);
    if (!result) {
        fprintf(stderr, "GetBaseTableColumnPositions store_result failed: %s\n", mysql_error(hnd));
        return;
    }

    if (mysql_num_fields(result) != 2) {
        fprintf(stderr, "GetBaseTableColumnPositions expected 2 columns, got %u\n", mysql_num_fields(result));
        mysql_free_result(result);
        return;
    }

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result))) {
        unsigned long* lengths = mysql_fetch_lengths(result);
        if (!lengths || !row || !row[0] || !row[1]) {
            continue;  /* skip malformed row */
        }
        if (lengths[0] == 0 || lengths[1] == 0) {
            continue;
        }
        /* Safe to compare: we have non-null row[0], row[1] and lengths. */
        const char* colname = row[0];
        const char* position = row[1];
        if (strlen(colname) != lengths[0] || strlen(position) != lengths[1]) {
            continue;  /* skip if not null-terminated / inconsistent */
        }
        if (strcmp(colname, idcol) == 0)
            idcolpos = atoi(position);
        else if (strcmp(colname, veccol) == 0)
            veccolpos = atoi(position);
    }  // while

    mysql_free_result(result);

    // debug_print(
    //     "GetBaseColumn %s %s = %d %d", idcol, veccol, idcolpos, veccolpos);
    // TODO: Replace with component-specific logging

    return;
}

void myvector_open_index_impl(char* vecid,
                              char* details,
                              char* pkidcol,
                              char* action,
                              char* extra,
                              char* result,
                              bool validateAgainstSchema);

/* Schema where myvector_columns view is installed (see sql/myvectorplugin.sql).
 * Default is "mysql"; override if the view is created in another database.
 */
static const char* kMyVectorColumnsSchema = "mysql";

/* OpenAllOnlineVectorIndexes() - Query MYVECTOR_COLUMNS view and open/load
 * all vector indexes that have online=Y i.e updated online when DMLs are
 * done on the base table. This routine is called during plugin init.
 */
void OpenAllOnlineVectorIndexes(MYSQL* hnd) {
    g_NonOnlineTables.clear();  // stale cache from previous session; rebuild with fresh data
    char query_buf[256];
    snprintf(query_buf, sizeof(query_buf),
             "select db,tbl,col,info from %s.myvector_columns",
             kMyVectorColumnsSchema);

    if (mysql_real_query(hnd, query_buf, strlen(query_buf))) {
        // TODO
        return;
    }

    MYSQL_RES* result = mysql_store_result(hnd);
    if (!result) {
        // TODO
        return;
    }

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result))) {
        unsigned long* lengths;
        lengths = mysql_fetch_lengths(result);

        char* dbname = row[0];
        char* tbl = row[1];
        char* col = row[2];
        char* info = row[3];

        if (!lengths[0] || !lengths[1] || !lengths[2] || !lengths[3] ||
            !dbname || !tbl || !col || !info) {
            // TODO
            continue;
        }

        // info_print("Got index %s %s %s [%s]", dbname, tbl, col, info);
        // TODO: Replace with component-specific logging

        MyVectorOptions vo(info);

        if (!vo.isValid()) {
            // TODO
            continue;
        }

        std::string online = vo.getOption("online");
        std::string idcol = vo.getOption("idcol");

        int idcolpos = 0, veccolpos = 0;
        GetBaseTableColumnPositions(
            hnd, dbname, tbl, idcol.c_str(), col, idcolpos, veccolpos);
        if (idcolpos == 0 || veccolpos == 0)
            continue;

        if (online == "y" || online == "Y") {
            char empty[1024] = {0};
            char action[] = "load";
            char vecid[1024];
            char result[MYVECTOR_BUFF_SIZE] = {0};
            snprintf(vecid, sizeof(vecid), "%s.%s.%s", dbname, tbl, col);
            // info was just read from information_schema by this same scan
            // (above), so it is already authoritative -- skip the redundant
            // re-validation that myvector_open_index_impl otherwise performs
            // for externally (UDF-)triggered calls.
            myvector_open_index_impl(
                vecid, info, empty, action, empty, result, false);
            /* A successful load writes nothing to result. On an error (e.g. a
             * missing or unknown index type) there is no index to keep up to
             * date, so do not register the column for online updates. */
            if (result[0]) {
                fprintf(stderr, "Online index %s not loaded: %s\n", vecid, result);
                continue;
            }

            snprintf(vecid, sizeof(vecid), "%s.%s", dbname, tbl);
            VectorIndexColumnInfo vc{col, idcolpos, veccolpos};
            vc.generation = ++g_registrationGen;
            g_OnlineVectorIndexes[vecid].push_back(vc);
        }
    }  // while

    mysql_free_result(result);
}

/* ValidateVectorIndexRequest() - component-build counterpart of the
 * plugin's function of the same name (src/myvector_binlog.cc); see that
 * file for the full rationale. Independently confirms, from
 * information_schema, that `vecid` ("db.table.column") names a real column
 * whose comment begins with "MYVECTOR COLUMN", and (when pkidcol is
 * non-empty) that pkidcol is a real column of the same table -- so a caller
 * cannot bypass MYVECTOR_INDEX_INTERNAL's checks (sql/myvector_install_component.sql)
 * by invoking myvector_search_open_udf directly. On success, *comment is set
 * to the column's real, authoritative comment text.
 */
bool ValidateVectorIndexRequest(const char* vecid,
                                const char* pkidcol,
                                std::string& comment,
                                std::string& error) {
    std::string vid(vecid);
    size_t p1 = vid.find('.');
    size_t p2 = (p1 == std::string::npos) ? std::string::npos : vid.find('.', p1 + 1);
    if (p1 == std::string::npos || p2 == std::string::npos) {
        error =
            "Please use the fully qualified vector column name: "
            "<database>.<table>.<column>.";
        return false;
    }
    std::string db = vid.substr(0, p1);
    std::string table = vid.substr(p1 + 1, p2 - p1 - 1);
    std::string column = vid.substr(p2 + 1);
    std::string pkid(pkidcol ? pkidcol : "");

    // MySQL identifiers are at most 64 characters / 256 bytes; reject
    // anything longer outright rather than query information_schema for a
    // name that could never legitimately match.
    constexpr size_t kMaxIdentLen = 256;
    if (db.size() > kMaxIdentLen || table.size() > kMaxIdentLen ||
        column.size() > kMaxIdentLen || pkid.size() > kMaxIdentLen) {
        error = "Vector column or id column name too long.";
        return false;
    }

    /* The file is read for every request, and only what this read gave is
     * used: a file that is gone or refused is an error, not a connection with
     * the settings of an earlier read (#380). */
    ConnConfig cfg;
    std::string why;
    if (!readConfigFile(myvector_config_file, &cfg, &why)) {
        error = "No connection settings for the index request: " + why + ".";
        return false;
    }

    MYSQL mysql;
    MYSQL* conn = mysql_init(&mysql);
    if (conn == nullptr) {
        secure_zero_string(cfg.password);
        error = "ValidateVectorIndexRequest: mysql_init failed (out of memory).";
        return false;
    }
    {
        std::string conn_host = cfg.host;
        std::string conn_user = cfg.user_id;
        std::string conn_password = cfg.password;
        std::string conn_socket = cfg.socket;
        std::string conn_port = cfg.port;
        secure_zero_string(cfg.password);
        bool connected = mysql_real_connect(
            &mysql,
            conn_host.c_str(),
            conn_user.c_str(),
            conn_password.c_str(),
            NULL,
            (conn_port.length() ? atoi(conn_port.c_str()) : 0),
            conn_socket.c_str(),
            CLIENT_IGNORE_SIGPIPE);
        secure_zero_string(conn_password);
        if (!connected) {
            error = std::string("Error connecting to validate vector index request: ") +
                    mysql_error(&mysql);
            return false;
        }
    }

    std::string edb = escape_sql_string_literal(db);
    std::string etable = escape_sql_string_literal(table);
    std::string ecolumn = escape_sql_string_literal(column);
    std::string epkid = pkid.empty() ? std::string() : escape_sql_string_literal(pkid);

    char query[2560];
    if (!pkid.empty())
        snprintf(query,
                 sizeof(query),
                 "SELECT column_name, column_comment FROM "
                 "information_schema.columns WHERE table_schema='%s' AND "
                 "table_name='%s' AND (column_name='%s' OR column_name='%s')",
                 edb.c_str(),
                 etable.c_str(),
                 ecolumn.c_str(),
                 epkid.c_str());
    else
        snprintf(query,
                 sizeof(query),
                 "SELECT column_name, column_comment FROM "
                 "information_schema.columns WHERE table_schema='%s' AND "
                 "table_name='%s' AND column_name='%s'",
                 edb.c_str(),
                 etable.c_str(),
                 ecolumn.c_str());

    bool found_column = false;
    bool found_pkid = pkid.empty();
    bool ok = false;
    if (!mysql_real_query(&mysql, query, strlen(query))) {
        MYSQL_RES* result = mysql_store_result(&mysql);
        if (result) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result))) {
                if (!row[0])
                    continue;
                if (column == row[0]) {
                    found_column = true;
                    if (row[1])
                        comment = row[1];
                } else if (!pkid.empty() && pkid == row[0]) {
                    found_pkid = true;
                }
            }
            mysql_free_result(result);
            static const std::regex myvector_col_re("^\\s*MYVECTOR COLUMN",
                                                     std::regex::icase);
            if (!found_column)
                error =
                    "Vector column not found. Please use the fully qualified "
                    "name: <database>.<table>.<column>.";
            else if (!std::regex_search(comment, myvector_col_re))
                error = "The specified column is not a MYVECTOR column.";
            else if (!found_pkid)
                error =
                    "The specified id column was not found on the same "
                    "table.";
            else
                ok = true;
        } else {
            error = std::string("Error validating vector index request: ") +
                    mysql_error(&mysql);
        }
    } else {
        error = std::string("Error validating vector index request: ") +
                mysql_error(&mysql);
    }

    mysql_close(&mysql);
    return ok;
}

/* BuildMyVectorIndexSQL - Build/Refresh the Vector Index! This function uses
 * SQL to fetch rows from the base table and put the ID & vector into the
 * vector index.
 */
void BuildMyVectorIndexSQL(const char* db,
                           const char* table,
                           const char* idcol,
                           const char* veccol,
                           const char* action,
                           const char* trackingColumn,
                           AbstractVectorIndex* vi,
                           char* errorbuf,
                           const MyVectorBuildResetFn& resetIndex) {
    strcpy(errorbuf, "SUCCESS");
    /* Read for every build; see ValidateVectorIndexRequest (#380). */
    ConnConfig cfg;
    {
        std::string why;
        if (!readConfigFile(myvector_config_file, &cfg, &why)) {
            snprintf(errorbuf, MYVECTOR_BUFF_SIZE,
                     "ERROR: no connection settings to build the vector index: %.300s.",
                     why.c_str());
            return;
        }
    }
    size_t nRows = 0;
    size_t nZero = 0;  // zero vectors a cosine index skipped
    // Declared here (before every `goto cleanup;` below, with no non-trivial
    // initializer) so the later plain assignment does not cross those jumps the way
    // a declaration-with-initializer at that point would ("jump crosses
    // initialization"). Only meaningful once assigned further down.
    bool saved = false;
    MYSQL mysql;
    MYSQL* conn = mysql_init(&mysql);
    if (conn == nullptr) {
        snprintf(errorbuf,
                 MYVECTOR_BUFF_SIZE,
                 "BuildMyVectorIndexSQL: mysql_init failed (out of memory).");
        fprintf(stderr, "BuildMyVectorIndexSQL: mysql_init failed (out of memory).\n");
        secure_zero_string(cfg.password);
        return;
    }
    MYSQL_RES* result = nullptr;
    char query[MYVECTOR_BUFF_SIZE];
    char esc_db[256], esc_table[256], esc_idcol[256], esc_veccol[256], esc_tracking[256];
    int n = 0;
    unsigned long current_ts = 0;
    std::string key;
    bool supportsIncr = false;
    VectorIndexColumnInfo vc{"", 0, 0};
    std::string savedBinlogFile;
    size_t savedBinlogPos = 0;

    fprintf(stderr,
            "BuildMyVectorIndexSQL %s %s %s %s %s %s.\n",
            db,
            table,
            idcol,
            veccol,
            action,
            trackingColumn);

    {
        std::string conn_host = cfg.host;
        std::string conn_user = cfg.user_id;
        std::string conn_password = cfg.password;
        std::string conn_socket = cfg.socket;
        std::string conn_port = cfg.port;
        if (!mysql_real_connect(
                &mysql,
                conn_host.c_str(),
                conn_user.c_str(),
                conn_password.c_str(),
                NULL,
                (conn_port.length() ? atoi(conn_port.c_str()) : 0),
                conn_socket.c_str(),
                CLIENT_IGNORE_SIGPIPE)) {
            snprintf(errorbuf,
                     MYVECTOR_BUFF_SIZE,
                     "Error in new connection to build vector index : %s.",
                     mysql_error(&mysql));
            secure_zero_string(conn_password);
            goto cleanup;
        }
        secure_zero_string(conn_password);
    }

    (void)mysql_autocommit(&mysql, false);

    if (!db || !table || !idcol || !veccol) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "BuildMyVectorIndexSQL: null identifier");
        goto cleanup;
    }
    escape_identifier(esc_db, sizeof(esc_db), db);
    escape_identifier(esc_table, sizeof(esc_table), table);
    escape_identifier(esc_idcol, sizeof(esc_idcol), idcol);
    escape_identifier(esc_veccol, sizeof(esc_veccol), veccol);

    snprintf(
        query, sizeof(query), "SET TRANSACTION ISOLATION LEVEL READ COMMITTED");
    if (mysql_real_query(&mysql, query, strlen(query))) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "SET isolation failed: %s", mysql_error(&mysql));
        goto cleanup;
    }

    n = snprintf(query, sizeof(query), "LOCK TABLES %s.%s READ", esc_db, esc_table);
    if (n < 0 || (size_t)n >= sizeof(query)) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "LOCK TABLES query too long");
        goto cleanup;
    }
    if (mysql_real_query(&mysql, query, strlen(query))) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "LOCK TABLES failed: %s", mysql_error(&mysql));
        goto cleanup;
    }

    n = snprintf(query, sizeof(query), "SELECT %s, %s FROM %s.%s",
                 esc_idcol, esc_veccol, esc_db, esc_table);
    if (n < 0 || (size_t)n >= sizeof(query)) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "SELECT query too long");
        goto cleanup;
    }

    current_ts = time(NULL);

    if (!strcmp(action, "refresh") || (trackingColumn && trackingColumn[0] != '\0')) {
        if (!trackingColumn) {
            snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "BuildMyVectorIndexSQL: null trackingColumn");
            goto cleanup;
        }
        escape_identifier(esc_tracking, sizeof(esc_tracking), trackingColumn);
        /* A build does not start from the watermark of the build or refresh
         * before it: its index is reset below, which also resets the
         * watermark, once the rows are read (#399). */
        unsigned long previous_ts = strcmp(action, "build") ? vi->getUpdateTs() : 0;
        char whereClause[1024];
        n = snprintf(whereClause, sizeof(whereClause),
                     " WHERE unix_timestamp(%s) > %lu AND unix_timestamp(%s) <= %lu",
                     esc_tracking, previous_ts, esc_tracking, current_ts);
        if (n < 0 || (size_t)n >= sizeof(whereClause)) {
            snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "WHERE clause too long");
            goto cleanup;
        }
        size_t qlen = strlen(query);
        size_t rem = sizeof(query) - qlen - 1;
        if (strlen(whereClause) >= rem) {
            snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "Query buffer overflow");
            goto cleanup;
        }
        strncat(query, whereClause, rem - 1);
        query[sizeof(query) - 1] = '\0';
    }

    if (mysql_real_query(&mysql, query, strlen(query))) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "Build query failed: %s", mysql_error(&mysql));
        goto cleanup;
    }

    result = mysql_store_result(&mysql);
    if (!result) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "store_result failed: %s", mysql_error(&mysql));
        goto cleanup;
    }

    /* The rows are here (mysql_store_result() has read them all), so nothing
     * below fails for the connection, the lock or the query: only now does a
     * build drop the index that was there (#399). Every error above leaves
     * that index as it was, in memory and saved. */
    if (resetIndex) {
        std::string why;
        if (!resetIndex(&why)) {
            snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "%.900s", why.c_str());
            goto cleanup;
        }
    }

    // Advance the incremental watermark only after the query and result are
    // confirmed good; doing it before would skip rows on a query failure.
    // (And after the reset above, which sets it to 0.)
    vi->setUpdateTs(current_ts);

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result))) {
        unsigned long* lengths = mysql_fetch_lengths(result);
        if (!lengths || !row)
            continue;
        char* idval = row[0];
        char* vec = row[1];
        if (!lengths[0] || !lengths[1] || !idval || !vec)
            continue;
        /* row[1] is whatever bytes are in the tracked column of a table any
         * ordinary client with INSERT/UPDATE privilege can write to; nothing
         * above checked its real length against what vi's dimension requires
         * before insertVector() reads a fixed stride from it (OOB read
         * otherwise -- audit run-1). insertVector() itself cannot validate
         * this: it only receives a bare pointer, never a length. */
        if (lengths[1] < MyVectorExpectedVectorBytes(vi)) {
            fprintf(stderr,
                    "BuildMyVectorIndexSQL: skipping undersized vector (%lu "
                    "bytes, need %lu) for id=%s.\n",
                    lengths[1],
                    MyVectorExpectedVectorBytes(vi),
                    idval);
            continue;
        }
        /* The online path skips these too; a build that kept them would
         * make a row's presence depend on when it was inserted (#334). */
        if (vi->isCosineMetric() && MyVectorIsZeroVector(vec, vi->getDimension())) {
            if (nZero++ < 5)
                MYVEC_LOG_WARN("Skipping zero-magnitude vector for cosine index"
                               " (pkid=%s), row is in table but not in index.",
                               idval);
            continue;
        }
        vi->insertVector(vec, 0, atol(idval));
        nRows++;
    }
    if (nZero > 0)
        MYVEC_LOG_WARN("Index %s: the build skipped %zu zero-magnitude vectors "
                       "(a cosine index cannot hold them).",
                       vi->getName().c_str(), nZero);

    mysql_free_result(result);
    result = nullptr;

    // Snapshot the binlog position using SHOW BINARY LOG STATUS on the same
    // connection that held the table lock during SELECT.  This gives a position
    // that is guaranteed to be >= every row we just read, so the listener will
    // not replay the original INSERT events.  Using currentBinlogPos instead
    // would use the listener's reconnect position, which can be earlier than
    // the rows we built from, causing double-insertion.
    {
        const char* show_q = "SHOW BINARY LOG STATUS";
        if (mysql_real_query(&mysql, show_q, strlen(show_q)) == 0) {
            MYSQL_RES* blres = mysql_store_result(&mysql);
            if (blres) {
                MYSQL_ROW blrow = mysql_fetch_row(blres);
                if (blrow && blrow[0] && blrow[1]) {
                    savedBinlogFile = blrow[0];
                    savedBinlogPos  = static_cast<size_t>(strtoull(blrow[1], nullptr, 10));
                    /* The same statement, under the same table lock: exactly
                     * the transactions the rows just read include. An index
                     * stored in InnoDB follows the binlog from this set
                     * (RFC-005 Phase 1b); without it the save below fails.
                     * Only a build: a refresh adds the rows its tracking
                     * column selects, not everything these transactions
                     * changed, so the set the index has stays as it is. */
                    if (mysql_num_fields(blres) >= 5 && vi->usesGtids() &&
                        !strcmp(action, "build"))
                        vi->setBaseGtids(blrow[4] ? blrow[4] : "");
                    /* Any other index: when it was built or refreshed, for a
                     * later DROP of its table to be compared with (#333). */
                    else if (!vi->usesGtids())
                        vi->setBuiltGtids(mysql_num_fields(blres) >= 5 && blrow[4]
                                              ? blrow[4]
                                              : "");
                }
                mysql_free_result(blres);
            }
        }
        if (savedBinlogFile.empty()) {
            // Fallback: use listener's current position if SHOW BINARY LOG STATUS failed.
            std::lock_guard<std::mutex> binlogMutex(binlog_stream_mutex_);
            savedBinlogFile = currentBinlogFile;
            savedBinlogPos  = currentBinlogPos;
        }
    }

    key = std::string(db) + "." + std::string(table);
    {
        std::lock_guard<std::mutex> binlogMutex(binlog_stream_mutex_);
        vi->setLastUpdateCoordinates(savedBinlogFile, savedBinlogPos);
        supportsIncr = vi->supportsIncrUpdates();
    }
    // GetBaseTableColumnPositions issues a MySQL query — call outside the mutex
    // so the binlog listener thread is not blocked during lazy discovery.
    if (supportsIncr) {
        int idcolpos = 0, veccolpos = 0;
        GetBaseTableColumnPositions(
            &mysql, db, table, idcol, veccol, idcolpos, veccolpos);
        vc = VectorIndexColumnInfo{veccol, idcolpos, veccolpos};
    }
    // Save outside the mutex: it can take seconds on a large index, and holding
    // binlog_stream_mutex_ that long would stall the listener thread for every other
    // online-tracked index, not just this one. `saved` is a plain assignment to the
    // variable declared (uninitialized) near the top of this function, before every
    // `goto cleanup;` above -- a declaration with an initializer here instead would
    // be ill-formed ("jump crosses initialization").
    saved = vi->saveIndex(myvector_index_dir, "build");
    {
        // One critical section for the outcome message, the online-index
        // registration and UNLOCK TABLES: a separate lock_guard per step would open a
        // window where the listener thread could see this table's build as "done"
        // (via errorbuf) before g_OnlineVectorIndexes actually contains it, and could
        // then skip a concurrent row event for it.
        std::lock_guard<std::mutex> binlogMutex(binlog_stream_mutex_);
        if (saved) {
            snprintf(errorbuf,
                     MYVECTOR_BUFF_SIZE,
                     "SUCCESS: Index created & saved at (%s %lu)"
                     ", rows : %lu.%s",
                     savedBinlogFile.c_str(),
                     (unsigned long)savedBinlogPos,
                     nRows,
                     nZero ? (" Skipped " + std::to_string(nZero) +
                              " zero-magnitude vectors (cosine).").c_str()
                           : "");
        } else if (!vi->storageError().empty()) {
            snprintf(errorbuf,
                     MYVECTOR_BUFF_SIZE,
                     "ERROR: index built but could not be saved: %s",
                     vi->storageError().c_str());
        } else {
            snprintf(errorbuf,
                     MYVECTOR_BUFF_SIZE,
                     "ERROR: index built but could not be saved to disk"
                     " (see the server log)");
        }
        if (supportsIncr) {
            // Replace any existing entry for this column; don't duplicate.
            auto& cols = g_OnlineVectorIndexes[key];
            auto it = std::find_if(cols.begin(), cols.end(),
                [&](const VectorIndexColumnInfo& c) {
                    return c.vectorColumn == vc.vectorColumn;
                });
            vc.generation = ++g_registrationGen;
            if (it != cols.end())
                *it = vc;
            else
                cols.push_back(vc);
        }
        snprintf(query, sizeof(query), "UNLOCK TABLES");
        int ret = 0;
        if ((ret = mysql_real_query(&mysql, query, strlen(query)))) {
            snprintf(errorbuf,
                     MYVECTOR_BUFF_SIZE,
                     "Error in unlocking table (%d) %s.",
                     ret,
                     mysql_error(&mysql));
        }
    }

cleanup:
    secure_zero_string(cfg.password);
    if (result)
        mysql_free_result(result);
    mysql_close(&mysql);
}

void myvector_checkpoint_index(const std::string& dbtable,
                               const std::string& veccol,
                               const std::string& binlogFile,
                               size_t binlogPos);

/* FlushOnlineVectorIndexes - flush or checkpoint all vector indexes that
 * registered for online binlog based DML updates. This routine is currently
 * called on every binlog file rotation. Binlog global mutex should be held
 * by caller so that current binlog filename and position are locked.
 */
void FlushOnlineVectorIndexes() {
    std::string binlog_file;
    size_t binlog_pos = 0;
    std::map<std::string, std::vector<VectorIndexColumnInfo>> snapshot;
    {
        std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
        binlog_file = currentBinlogFile;
        binlog_pos = currentBinlogPos;
        snapshot = g_OnlineVectorIndexes;
    }
    gqueue_.wait_until_empty();
    for (auto const& [key, cols] : snapshot) {
        for (auto const& ci : cols) {
            myvector_checkpoint_index(key,
                                      ci.vectorColumn,
                                      binlog_file,
                                      binlog_pos);
        }
    }
}

namespace myvector_component {

static GtidListenerState listener_gtid_state(MyVectorGtidSet* seen);
static void listener_conn_ids(std::vector<unsigned long>* ids);
static bool listener_off(std::string* why, std::string* brief);

class MyVectorBinlogServiceImpl : public MyVectorBinlogService {
public:
    /* What a load of an index stored in InnoDB needs to know (see
     * GtidListenerState). Any thread. */
    GtidListenerState gtid_state(MyVectorGtidSet* seen) {
        std::lock_guard<std::mutex> l(gtid_mutex_);
        if (gtid_phase_ == GtidListenerState::kNotRunning ||
            std::this_thread::get_id() == listener_thread_id_)
            return GtidListenerState::kNotRunning;
        if (gtid_phase_ == GtidListenerState::kStreaming) {
            *seen = applied_;
            if (in_trx_)
                seen->add(open_gtid_);
        }
        return gtid_phase_;
    }

    /* Whether nothing applies row changes to online indexes, and why (#380):
     * a build or load of an online=Y index then warns its caller. Any thread. */
    bool off(std::string* why, std::string* brief) {
        const ListenerOff state = listener_off_.load();
        if (state == ListenerOff::kRunning && !listener_exited_.load())
            return false;
        if (state == ListenerOff::kNoSettings) {
            *why = std::string(myvector_config_file ? myvector_config_file
                                                    : "the config file") +
                   " was missing, refused or without connection settings when the "
                   "component started";
            *brief = "no myvector.cnf settings at start";
        } else if (state == ListenerOff::kDisabled) {
            *why = *brief = "the binlog listener is disabled";
        } else {
            *why = "the binlog listener has stopped (see the lines before this one)";
            *brief = "the binlog listener stopped";
        }
        return true;
    }

    MyVectorBinlogServiceImpl() : binlog_thread_(nullptr) {
        shutdown_binlog_thread_.store(false);
    }

    ~MyVectorBinlogServiceImpl() override {
        stop_binlog_monitoring();
    }

    int start_binlog_monitoring() override {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        adopt_foreign_state_.store(false);
        return start_locked(true);
    }

    int restart_binlog_monitoring(bool* copied) override {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        stop_locked();  // joins the threads: nothing below races with them
        {
            std::lock_guard<std::mutex> lock(conn_ids_mutex_);
            conn_ids_.clear();  // they end by themselves within about a second
        }
        {
            /* What the stopped thread registered: its start registers the
             * online columns again, and a column must not be there twice. */
            std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
            g_OnlineVectorIndexes.clear();
        }
        {
            std::lock_guard<std::mutex> l(gtid_mutex_);
            applied_ = MyVectorGtidSet();
            open_gtid_ = MyVectorGtid();
            in_trx_ = false;
            item_gtid_ = nullptr;
        }
        /* The new thread reads nothing a second time: an index loaded at its
         * start needs every event after its own position. */
        restream_wanted_.store(false);
        restream_ = false;
        replay_file_.clear();
        replay_pos_ = 0;
        user_change_since_ckpt_ = true;
        /* A server copied from another one has that server's saved stream
         * position, and its listener does not start (preflight). The caller
         * has just made this server the writer: the position is dropped, and
         * the start is chosen from what the indexes hold. */
        adopt_foreign_state_.store(true);
        adopted_foreign_state_.store(false);
        /* The settings that apply at component start stay as they are: a
         * takeover must not put an edited retention period (or chunk size,
         * or mode) in force. */
        start_locked(false);
        /* Until the new thread has loaded the online indexes and chosen its
         * start, has given up, or a minute has passed (it may be waiting for
         * the server). */
        bool streaming = false;
        if (binlog_thread_) {
            for (int i = 0; i < 600 && !streaming && !listener_exited_.load(); i++) {
                {
                    std::lock_guard<std::mutex> l(gtid_mutex_);
                    streaming = gtid_phase_ == GtidListenerState::kStreaming ||
                                gtid_phase_ == GtidListenerState::kUnknown;
                }
                if (!streaming)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        if (copied)
            *copied = adopted_foreign_state_.load();
        if (streaming)
            return 0;
        /* Not there after a minute is not the same as not running: a thread
         * that is still loading indexes will get there, and its indexes must
         * not be reported as lost. */
        return binlog_thread_ && !listener_exited_.load() ? 1 : 2;
    }

    int start_locked(bool apply_settings) {
        if (binlog_thread_) {
            // Already running
            return 0;
        }
        // Initialize global variables that will be used by the thread function.
        // In a proper component, these would be member variables or passed via context.
        // For now, we reuse the existing global approach to minimize changes during migration.
        // myvector_config_file and other configs should come from component services/configs.
        {
            std::string why;  // logged below as "no connection settings"
            readConfigFile(myvector_config_file, &conn_, &why);
        }
        if (apply_settings)
            applyChunkSettings();
        /* Replicated mode: indexes other servers write are followed whether
         * or not this server has online indexes or a listener (4.10). */
        if (myvector_store::replicated() && follower_thread_ == nullptr) {
            stop_follower_.store(false);
            follower_thread_ =
                new std::thread(&MyVectorBinlogServiceImpl::follower_loop_fn, this);
        }

        myvector_set_listener_off(&listener_off);
        if (myvector_feature_level & 1) {
            // info_print("Binlog event thread is disabled!");
            // TODO: Replace with component-specific logging
            secure_zero_string(conn_.password);
            listener_off_.store(ListenerOff::kDisabled);
            return 0;
        }

        if (conn_.user_id.empty()) {
            // No credentials/config — treat as binlog disabled rather than
            // failing INSTALL COMPONENT. Component init succeeds; binlog
            // monitoring stays off until config is provided and component
            // is reinstalled.
            fprintf(stderr,
                    "MyVector: no connection settings in %s; online index "
                    "updates (online=Y) are off.\n",
                    myvector_config_file ? myvector_config_file : "(none)");
            secure_zero_string(conn_.password);
            listener_off_.store(ListenerOff::kNoSettings);
            return 0;
        }

        // The binlog thread connects back to this server. Do not try that here:
        // when MySQL loads the component at startup it does not accept
        // connections yet, so the thread retries until it can (#186).
        shutdown_binlog_thread_.store(false);
        listener_exited_.store(false);
        gqueue_.clear_shutdown();  // reset for restart (stop sets it, never clears)
        myvector_set_gtid_listener(&listener_gtid_state);
        myvector_set_listener_conn_ids(&listener_conn_ids);
        listener_off_.store(ListenerOff::kRunning);
        binlog_thread_ = new std::thread(&MyVectorBinlogServiceImpl::binlog_loop_fn, this, myvector_index_bg_threads);
        return 0;
    }

    /* The listener's sessions on this server, current and earlier. */
    void conn_ids(std::vector<unsigned long>* ids) {
        std::lock_guard<std::mutex> lock(conn_ids_mutex_);
        *ids = conn_ids_;
    }

    std::string stop_and_list_connections() override {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        stop_locked();  // joins the thread, so the list below is final
        std::lock_guard<std::mutex> lock(conn_ids_mutex_);
        std::string ids;
        for (unsigned long id : conn_ids_) {
            if (!ids.empty())
                ids += ",";
            ids += std::to_string(id);
        }
        conn_ids_.clear();
        return ids;
    }

    int stop_binlog_monitoring() override {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        return stop_locked();
    }

private:
    // Serializes start/stop: myvector_binlog_stop() can run in several sessions at
    // once, and component init/deinit run in yet another.
    std::mutex lifecycle_mutex_;

    /* The follower's poll (RFC-005 4.10): once a second, look at index_meta
     * and load what other servers stored. Its work runs on the storage
     * thread; this thread only decides and waits. */
    std::thread* follower_thread_ = nullptr;
    std::atomic<bool> stop_follower_{false};
    void follower_loop_fn() {
        while (!stop_follower_.load()) {
            myvector_follow_stored_indexes(g_follower_wait_timeout_sec.load());
            /* Catch-up (Phase 2c): an index was brought to a new checkpoint.
             * Asked once for the whole poll, however many were. */
            if (myvector_catchup_wanted())
                restream_wanted_.store(true);
            for (int i = 0; i < 10 && !stop_follower_.load(); i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        mysql_thread_end();  // opening an index reads its column comment over a connection
    }

    int stop_locked() {
        if (follower_thread_) {
            stop_follower_.store(true);
            follower_thread_->join();
            delete follower_thread_;
            follower_thread_ = nullptr;
        }
        if (!binlog_thread_) {
            return 0;
        }
        shutdown_binlog_thread_.store(true);
        gqueue_.request_shutdown();  // unblock worker threads so they can exit
        binlog_thread_->join();
        delete binlog_thread_;
        binlog_thread_ = nullptr;
        listener_off_.store(ListenerOff::kStopped);
        // Join workers here so we never leave them running (safety net if
        // binlog_loop_fn exited early; otherwise they are already joined there).
        for (auto& t : worker_threads_) {
            if (t.joinable())
                t.join();
        }
        worker_threads_.clear();
        set_gtid_phase(GtidListenerState::kNotRunning);
        {
            std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
            persist_state_snapshot(currentBinlogFile, currentBinlogPos);
        }
        // Success. Return 0 (the component framework convention: 0 = success,
        // non-zero = failure). This value is propagated by
        // myvector_component_deinit(); returning non-zero here made
        // UNINSTALL COMPONENT report ERROR 3538 whenever the binlog thread had
        // been running. No caller depends on distinguishing "was running".
        return 0;
    }

private:
    std::atomic<bool> shutdown_binlog_thread_;
    std::thread* binlog_thread_;
    /* The connection settings the listener started with: written by
     * start_locked() only, while no listener thread exists; read by that
     * thread. A later read of the file for a build does not touch them. */
    ConnConfig conn_;
    /* Why no listener thread runs, as start_locked() and stop_locked() left
     * it; a thread that ended by itself shows in listener_exited_. */
    enum class ListenerOff { kRunning, kNoSettings, kDisabled, kStopped };
    std::atomic<ListenerOff> listener_off_{ListenerOff::kStopped};
    std::vector<std::thread> worker_threads_;
    MYSQL* binlog_mysql_conn_ = nullptr;
    // Server connection ids of the binlog connections opened by the thread. Each
    // one runs SET statements, so its server session holds a reference to this
    // component's event_tracking_parse service until it ends (#155, #189).
    std::mutex conn_ids_mutex_;
    std::vector<unsigned long> conn_ids_;
    static constexpr size_t kMaxConnIds = 64;
    std::string server_uuid_;
    std::string start_binlog_file_;
    size_t start_binlog_pos_ = 4;

    /* ---- GTID tracking, for online indexes stored in InnoDB (RFC-005 Phase
     * 1b). applied_ is every transaction in the binlog before the listener's
     * position that it has read to the end; open_gtid_ the one it is inside
     * (in_trx_). gtid_known_: applied_ is complete, i.e. the listener knew the
     * set at the position it started from; without that nothing may be
     * recorded as applied. Written by the listener thread under gtid_mutex_;
     * read by loads on other threads through gtid_state(). */
    std::mutex gtid_mutex_;
    MyVectorGtidSet applied_;
    MyVectorGtid open_gtid_;
    bool in_trx_ = false;
    bool gtid_known_ = false;
    bool gtid_decode_warned_ = false;
    bool compressed_warned_ = false;
    /// a transaction was read whose GTID or row changes could not be: applied_
    /// then lacks something that precedes the position, and a saved position
    /// must not be paired with it (a restart starts from a file's beginning,
    /// whose Previous_gtids is complete)
    bool applied_incomplete_ = false;
    bool first_after_gtid_ = false;  ///< the next event follows a GTID event directly
    GtidListenerState gtid_phase_ = GtidListenerState::kNotRunning;
    std::thread::id listener_thread_id_;
    std::shared_ptr<const MyVectorGtid> item_gtid_;  ///< open_gtid_, for queued row changes
    std::chrono::steady_clock::time_point last_gtid_checkpoint_;
    /// the transactions before (start_binlog_file_, start_binlog_pos_), when
    /// preflight knows them (saved state, or the server's current position)
    bool start_gtids_valid_ = false;
    /// set by restart_binlog_monitoring(), read by the listener thread it starts
    std::atomic<bool> adopt_foreign_state_{false};
    std::atomic<bool> adopted_foreign_state_{false};
    /// the listener thread has ended (by itself or asked to)
    std::atomic<bool> listener_exited_{false};
    MyVectorGtidSet start_gtids_;

    void set_gtid_phase(GtidListenerState p) {
        std::lock_guard<std::mutex> l(gtid_mutex_);
        gtid_phase_ = p;
    }

    /* A GTID event: the transaction before it is complete, this one starts. */
    void begin_transaction(int type, const unsigned char* event_buf,
                           unsigned long event_len) {
        MyVectorGtid g;
        bool ok = false;
        if (event_len > EVENT_HEADER_LENGTH) {
            const unsigned char* body = event_buf + EVENT_HEADER_LENGTH;
            size_t len = event_len - EVENT_HEADER_LENGTH;
            if (type == 33)
                ok = myvector_decode_gtid_event(body, len, &g);
            else if (type == 42)
                ok = myvector_decode_tagged_gtid_event(body, len, &g);
        }
        if (!ok) {
            g = MyVectorGtid();
            /* Type 34 is a transaction without a GTID (gtid_mode is not ON).
             * Either way its row changes are applied and it is never recorded
             * as included, so a restart applies them again, which is harmless;
             * but an index that misses a GTID can't start from a later binlog
             * file, so say so once. */
            if (type != 34 && !gtid_decode_warned_) {
                fprintf(stderr,
                        "MyVector: a GTID event (type %d) could not be decoded; online "
                        "indexes stored in InnoDB will replay from before it after a "
                        "restart.\n",
                        type);
                gtid_decode_warned_ = true;
            }
        }
        std::lock_guard<std::mutex> l(gtid_mutex_);
        if (in_trx_)
            applied_.add(open_gtid_);
        if (!ok)
            applied_incomplete_ = true;
        open_gtid_ = g;
        in_trx_ = true;
        item_gtid_ = g.valid() ? std::make_shared<const MyVectorGtid>(g) : nullptr;
    }

    /* The open transaction's row changes could not be read: it ends without
     * being recorded as applied. */
    void skip_transaction() {
        if (!compressed_warned_) {
            fprintf(stderr,
                    "MyVector: the binlog has compressed transactions "
                    "(binlog_transaction_compression); the listener can't read their "
                    "row changes, so online indexes miss them. Turn it off and "
                    "rebuild the indexes.\n");
            compressed_warned_ = true;
        }
        user_change_since_ckpt_ = true;  // unread: it may change anything
        std::lock_guard<std::mutex> l(gtid_mutex_);
        in_trx_ = false;
        open_gtid_ = MyVectorGtid();
        item_gtid_ = nullptr;
        applied_incomplete_ = true;
    }

    /* The open transaction's last event has been read. */
    void end_transaction() {
        std::lock_guard<std::mutex> l(gtid_mutex_);
        if (!in_trx_)
            return;
        applied_.add(open_gtid_);
        in_trx_ = false;
    }

    /* Decide where the stream starts and which transactions precede that
     * position (RFC-005 4.10 Resume). First connection only, after the online
     * indexes were loaded. An index stored in InnoDB includes the transactions
     * of its base set; the stream must start at a point whose preceding
     * transactions are all in that set, or changes would be missed. Such a
     * point is the start of the newest binlog file whose Previous_gtids is a
     * subset of the base set. With no such file left the index can't be
     * brought up to date and is unloaded. */
    void choose_gtid_start(MYSQL* hnd, bool again = false) {
        MyVectorGtidSet before;
        bool known = false, have_files = false, failed = false, start_gone = false;
        std::vector<std::pair<std::string, MyVectorGtidSet>> indexes;
        /* Followers' catch-up (RFC-005 4.10): the indexes loaded so far get
         * their start here (see maybe_restream(), which does this itself
         * when the stream starts again). */
        if (!again)
            myvector_catchup_point(nullptr);
        myvector_gtid_indexes(&indexes);
        /* Chosen again for followers only. An index this server writes has
         * applied everything read so far and is not judged a second time:
         * it applies what is read again once more, which changes nothing. */
        if (again)
            indexes.erase(std::remove_if(indexes.begin(), indexes.end(),
                                         [](const std::pair<std::string, MyVectorGtidSet>& ix) {
                                             return !myvector_index_follows(ix.first);
                                         }),
                          indexes.end());
        /* A follower applies what replication brought, which is in this
         * server's binary logs only with log_replica_updates. */
        {
            bool logged = true, read = true, asked = false;
            for (auto it = indexes.begin(); it != indexes.end();) {
                if (!myvector_index_follows(it->first)) {
                    ++it;
                    continue;
                }
                if (!asked) {
                    asked = true;
                    std::string lru;
                    /* On a server that is still starting the statement may
                     * fail. Not read is not ON: the index then follows the
                     * checkpoints, and the next one asks again. */
                    read = false;
                    for (int attempt = 0; attempt < 5 && !read; attempt++) {
                        if (attempt > 0)
                            std::this_thread::sleep_for(std::chrono::seconds(1));
                        read = fetch_global(hnd, "log_replica_updates", &lru);
                    }
                    logged = read && lru != "0" && lru != "OFF";
                }
                if (logged) {
                    ++it;
                    continue;
                }
                myvector_gtid_index_stale(
                    it->first,
                    read ? "log_replica_updates is OFF on this server: what replication "
                           "brings is not in its binary logs"
                         : "log_replica_updates could not be read on this server (the "
                           "next checkpoint tries again)",
                    it->second);
                it = indexes.erase(it);
            }
        }
        /* The lookups are SQL statements on a server that may still be
         * starting. One that fails says nothing about the binary logs, so try
         * again for a while before giving an index up. */
        for (int attempt = 0;; attempt++) {
            failed = false;
            known = start_gtids_valid_;
            if (known) {
                /* A saved position's set is what the listener had read up to
                 * it. Purged transactions precede any position here too. In
                 * normal running they are already in that set; after a
                 * restore, a clone or a reset of the binary logs they are
                 * not, and the saved file name may even exist again with
                 * other content. */
                before = start_gtids_;
                MyVectorGtidSet purged;
                if (fetch_purged_gtids(hnd, &purged)) {
                    before.unionWith(purged);
                } else {
                    /* Without the purged set the saved one proves nothing:
                     * don't call the start known. If the retries run out,
                     * the indexes are refused rather than resumed from a
                     * position nobody verified. */
                    failed = true;
                    known = false;
                }
            }
            std::vector<std::string> files;
            have_files = false;
            auto list_files = [&]() {
                if (!have_files) {
                    files.clear();
                    have_files = fetch_binary_logs(hnd, &files);
                    failed = failed || !have_files;
                }
                return have_files;
            };
            if (!known) {
                /* A position inside a file says nothing about the transactions
                 * before it; the start of a file does. Replaying the rest of
                 * the file is harmless: indexes skip what they already include. */
                std::string file = start_binlog_file_;
                if (file.empty() && list_files() && !files.empty())
                    file = files.front();
                if (!file.empty()) {
                    if (fetch_previous_gtids(hnd, file, &before)) {
                        start_binlog_file_ = file;
                        start_binlog_pos_ = 4;
                        start_gtids_ = before;
                        start_gtids_valid_ = true;
                        known = true;
                    } else {
                        failed = true;
                    }
                }
            }
            std::map<std::string, MyVectorGtidSet> prev;  // Previous_gtids by file
            auto rank = [&](const std::string& f) {
                auto it = std::find(files.begin(), files.end(), f);
                return it == files.end() ? files.size() : (size_t)(it - files.begin());
            };
            /* A saved start file that has been purged can't be opened, however
             * well its GTID set suits the indexes: they need a retained file. */
            start_gone = known && !indexes.empty() && list_files() &&
                         rank(start_binlog_file_) == files.size();
            for (const auto& ix : indexes) {
                if (known && !start_gone && ix.second.containsAll(before))
                    continue;  // the chosen start is early enough for this index
                if (!list_files())
                    break;
                for (size_t i = files.size(); i-- > 0;) {
                    if (!prev.count(files[i]) &&
                        !fetch_previous_gtids(hnd, files[i], &prev[files[i]])) {
                        prev.erase(files[i]);
                        failed = true;
                        break;
                    }
                    if (!ix.second.containsAll(prev[files[i]]))
                        continue;
                    /* Also when it is the start file itself: the start chosen so
                     * far is then a later position in it (a saved position), and
                     * this index needs the file from its beginning. */
                    if (!known || start_gone || i <= rank(start_binlog_file_)) {
                        start_gone = false;
                        fprintf(stderr,
                                "MyVector: replaying the binlog from %s for index %s.\n",
                                files[i].c_str(), ix.first.c_str());
                        start_binlog_file_ = files[i];
                        start_binlog_pos_ = 4;
                        before = prev[files[i]];
                        start_gtids_ = before;
                        start_gtids_valid_ = true;
                        known = true;
                    }
                    break;
                }
            }
            if (!failed || attempt >= 30 || shutdown_binlog_thread_.load())
                break;
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        for (const auto& ix : indexes)
            if (!known || start_gone || !ix.second.containsAll(before))
                myvector_gtid_index_stale(
                    ix.first,
                    !failed
                        ? "the binary logs since its last checkpoint are no longer on "
                          "this server"
                        : "the binary logs since its last checkpoint could not be "
                          "located (the MyVector user needs REPLICATION CLIENT and "
                          "REPLICATION SLAVE)",
                    ix.second);
        if (!known)
            fprintf(stderr,
                    "MyVector: the GTID set at the binlog start position could not be "
                    "read; online indexes stored in InnoDB will not be checkpointed.\n");
        std::lock_guard<std::mutex> l(gtid_mutex_);
        applied_ = before;
        open_gtid_ = MyVectorGtid();
        in_trx_ = false;
        item_gtid_ = nullptr;
        gtid_known_ = known;
        if (!again)
            last_gtid_checkpoint_ = std::chrono::steady_clock::now();
    }

    /* Catch-up in memory on followers (RFC-005 4.10, Phase 2c). A follower's
     * index applies the row changes of the transactions its checkpoint does
     * not include. When it is brought to a new checkpoint, the listener has
     * already read some of those, and their changes went with the old graph:
     * the stream starts again, at a point chosen as at the first start
     * (choose_gtid_start()), early enough for that checkpoint. What is read a
     * second time is skipped by every index that has it: by its GTID set, or,
     * for an index that goes by position, by the position the stream was at
     * (replay_file_, replay_pos_).
     *
     * Between two transactions and with the queue empty, like a checkpoint.
     * True if the caller is to close the stream and connect again. */
    std::atomic<bool> restream_wanted_{false};
    bool restream_ = false;  ///< the next connection chooses its start again
    std::string replay_file_;
    size_t replay_pos_ = 0;
    bool maybe_restream() {
        if (!restream_wanted_.load() || in_trx_)
            return false;
        restream_wanted_.store(false);
        gqueue_.wait_until_empty();
        std::string file;
        size_t pos = 0;
        {
            std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
            file = currentBinlogFile;
            pos = currentBinlogPos;
        }
        if (file.empty() || pos == 0)
            return false;
        {
            std::lock_guard<std::mutex> l(gtid_mutex_);
            start_gtids_ = applied_;
            start_gtids_valid_ = gtid_known_ && !applied_incomplete_;
        }
        /* An index that waits for this keeps its checkpoint's set, and the
         * start is chosen for it. Every other index that goes by GTID has
         * applied what was read so far, and skips it from here on. */
        std::vector<std::string> waiting;
        myvector_catchup_point(&start_gtids_, &waiting);
        /* A follower runs no build that would register its column for row
         * events, and the listener looks a table up only when it first sees
         * it: before the column was an online vector column, perhaps, or
         * when only another column of the table was. A follower's index
         * also stays open when its table is dropped, with its registration,
         * and the table may come back with its columns elsewhere. So the
         * table is looked up again for each index that starts here. */
        for (const std::string& vecid : waiting) {
            const size_t dot = vecid.rfind('.');
            const size_t dot0 = vecid.find('.');
            if (dot == std::string::npos || dot0 == dot)
                continue;
            const std::string key = vecid.substr(0, dot);
            auto found = discoverOnlineColumns(key.substr(0, dot0), key.substr(dot0 + 1));
            /* Also when nothing was found, which may be a connection that
             * failed: the table's next event then looks it up once more. */
            g_NonOnlineTables.erase(key);
            if (found.empty())
                continue;  // what is registered stays
            std::lock_guard<std::mutex> lk(binlog_stream_mutex_);
            auto& cols = g_OnlineVectorIndexes[key];
            for (auto vc : found) {
                auto it = std::find_if(cols.begin(), cols.end(),
                                       [&](const VectorIndexColumnInfo& c) {
                                           return c.vectorColumn == vc.vectorColumn;
                                       });
                if (it == cols.end()) {
                    vc.generation = ++g_registrationGen;
                    cols.push_back(vc);
                } else if (it->idColumnPosition != vc.idColumnPosition ||
                           it->vecColumnPosition != vc.vecColumnPosition) {
                    vc.generation = ++g_registrationGen;
                    *it = vc;
                }
            }
        }
        start_binlog_file_ = file;
        start_binlog_pos_ = pos;
        /* Still inside an earlier replay: that one's end is the later. */
        if (replay_file_.empty() || isAfter(file, pos, replay_file_, replay_pos_)) {
            replay_file_ = file;
            replay_pos_ = pos;
        }
        restream_ = true;
        return true;
    }

    /* Checkpoint the online indexes stored in InnoDB when the interval has
     * passed (RFC-005 4.4, D3). Only between two transactions and with the
     * queue empty: then each graph is exactly its base set plus applied_. The
     * listener reads no events meanwhile, so updates wait, none is lost. */
    void maybe_checkpoint_gtid_indexes() {
        if (!gtid_known_ || in_trx_)
            return;
        auto now = std::chrono::steady_clock::now();
        if (now - last_gtid_checkpoint_ <
            std::chrono::seconds(g_checkpoint_interval_sec.load()))
            return;
        std::map<std::string, std::vector<VectorIndexColumnInfo>> snapshot;
        {
            std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
            snapshot = g_OnlineVectorIndexes;
        }
        gqueue_.wait_until_empty();
        MyVectorGtidSet applied;
        {
            std::lock_guard<std::mutex> l(gtid_mutex_);
            applied = applied_;
        }
        /* Whether anything but the stored indexes changed since the last
         * round (RFC-005 4.10): see GraphSource::unlogged. */
        const bool own_only = !user_change_since_ckpt_;
        user_change_since_ckpt_ = false;
        for (auto const& [key, cols] : snapshot)
            for (auto const& ci : cols)
                myvector_checkpoint_index_gtids(key + "." + ci.vectorColumn, applied,
                                                own_only);
        last_gtid_checkpoint_ = std::chrono::steady_clock::now();
    }
    /* A transaction that changes something other than the myvector schema
     * has been read since the last checkpoint round (listener thread only).
     * True at first: what came before the listener started is not known. */
    bool user_change_since_ckpt_ = true;

    /* Online indexes that are to change backend (RFC-005 4.11) do it here:
     * between two transactions and with the queue empty, each graph holds
     * exactly the row changes before the listener's position. Asked a few
     * times a second at most; the listener reads no events meanwhile. */
    std::chrono::steady_clock::time_point last_migration_poll_;
    void maybe_serve_migrations() {
        if (in_trx_)
            return;
        auto now = std::chrono::steady_clock::now();
        if (now - last_migration_poll_ < std::chrono::milliseconds(200))
            return;
        last_migration_poll_ = now;
        if (!myvector_migrations_wanted())
            return;
        gqueue_.wait_until_empty();
        MyVectorListenerPoint at;
        {
            std::lock_guard<std::mutex> l(gtid_mutex_);
            at.applied = applied_;
            at.gtids_known = gtid_known_ && !applied_incomplete_;
        }
        {
            std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
            at.file = currentBinlogFile;
            at.pos = currentBinlogPos;
        }
        if (at.file.empty() || at.pos == 0)
            return;
        at.replaying = !replay_file_.empty() &&
                       isAfter(replay_file_, replay_pos_, at.file, at.pos);
        myvector_serve_migrations(at);
    }

    // MySQL error codes (mysqld_error.h) for a failed login.
    static constexpr unsigned int kErAccessDenied = 1045;
    static constexpr unsigned int kErAccessDeniedNoPassword = 1698;

    enum class Preflight { kOk, kRetry, kFatal };

    // Connects once to read the server UUID and the binlog position to start
    // from. kRetry: the server does not accept the connection yet (it is still
    // starting), try again later. kFatal: retrying cannot help.
    Preflight preflight_binlog_state() {
        MYSQL mysql;
        if (!mysql_init(&mysql)) {
            return Preflight::kFatal;
        }
        // This runs in a retry loop while the server starts. Bound each attempt so a
        // handshake that never completes cannot hold up stop_binlog_monitoring().
        unsigned int connect_timeout_sec = 2;
        mysql_options(&mysql, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout_sec);
        unsigned int read_timeout_sec = 5;
        mysql_options(&mysql, MYSQL_OPT_READ_TIMEOUT, &read_timeout_sec);
        MYSQL* mysql_ptr = &mysql;
        std::string conn_host = conn_.host;
        std::string conn_user = conn_.user_id;
        std::string conn_password = conn_.password;
        std::string conn_socket = conn_.socket;
        std::string conn_port = conn_.port;
        if (!mysql_real_connect(
                mysql_ptr,
                conn_host.c_str(),
                conn_user.c_str(),
                conn_password.c_str(),
                NULL,
                (conn_port.length() ? atoi(conn_port.c_str()) : 0),
                conn_socket.c_str(),
                CLIENT_IGNORE_SIGPIPE)) {
            // Keep conn_.password: the caller retries with it.
            secure_zero_string(conn_password);
            unsigned int err = mysql_errno(mysql_ptr);
            mysql_close(mysql_ptr);
            if (err == kErAccessDenied || err == kErAccessDeniedNoPassword) {
                fprintf(stderr,
                        "MyVector: binlog listener cannot log in as '%s' "
                        "(error %u); online index updates (online=Y) are off.\n",
                        conn_.user_id.c_str(), err);
                return Preflight::kFatal;
            }
            return Preflight::kRetry;
        }
        secure_zero_string(conn_password);
        /* Do not clear conn_.password here; binlog_loop_fn needs it next. */

        if (!fetch_server_uuid(mysql_ptr, &server_uuid_)) {
            mysql_close(mysql_ptr);
            return Preflight::kRetry;
        }

        BinlogState state;
        bool has_state = load_binlog_state(&state);
        if (has_state && state.server_uuid != server_uuid_ && adopt_foreign_state_.load()) {
            /* MYVECTOR_INDEX_TAKEOVER on a copy of another server. Removed,
             * not kept until the next save: a restart before that would find
             * it again and leave the listener off. */
            if (std::remove(binlog_state_path().c_str()) != 0) {
                fprintf(stderr,
                        "MyVector: the saved binlog state of another server (%s) could "
                        "not be removed; online index updates (online=Y) are off.\n",
                        binlog_state_path().c_str());
                mysql_close(mysql_ptr);
                return Preflight::kFatal;
            }
            fprintf(stderr,
                    "MyVector: this server was copied from another one (server_uuid %s): "
                    "its saved binlog position is dropped. Online indexes stored in "
                    "files (storage=file) must be built again on this server.\n",
                    state.server_uuid.c_str());
            adopted_foreign_state_.store(true);
            has_state = false;
        }
        if (has_state && state.server_uuid != server_uuid_) {
            fprintf(stderr,
                    "MyVector: saved binlog state belongs to another server "
                    "(server_uuid %s); online index updates (online=Y) are off.\n",
                    state.server_uuid.c_str());
            mysql_close(mysql_ptr);
            return Preflight::kFatal;
        }

        start_gtids_valid_ = false;
        if (has_state) {
            start_binlog_file_ = state.binlog_file;
            start_binlog_pos_ = state.binlog_pos;
            start_gtids_valid_ = state.has_gtids && start_gtids_.parse(state.gtids);
        } else {
            start_binlog_file_ = myvector_find_earliest_binlog_file();
            if (start_binlog_file_.empty()) {
                // No registered online indexes — anchor at the current master
                // position so reinstall doesn't replay the full binlog history
                // (which can cause many seconds of lag on large datasets).
                // MySQL 8.4+ uses SHOW BINARY LOG STATUS; older uses SHOW MASTER STATUS.
                // Try SHOW BINARY LOG STATUS (MySQL 8.4+), then SHOW MASTER STATUS (8.0).
                auto try_show_binlog_status = [&](const char* q) {
                    if (!start_binlog_file_.empty()) return;
                    if (mysql_real_query(mysql_ptr, q, strlen(q)) != 0) return;
                    MYSQL_RES* ms = mysql_store_result(mysql_ptr);
                    if (!ms) return;
                    MYSQL_ROW r = mysql_fetch_row(ms);
                    if (r && r[0] && r[1]) {
                        start_binlog_file_ = r[0];
                        start_binlog_pos_ = (size_t)strtoull(r[1], nullptr, 10);
                        // File, Position, ..., Executed_Gtid_Set: one statement,
                        // so the set is exactly what precedes the position.
                        start_gtids_valid_ = mysql_num_fields(ms) >= 5 &&
                                             start_gtids_.parse(r[4] ? r[4] : "");
                    }
                    mysql_free_result(ms);
                };
                try_show_binlog_status("SHOW BINARY LOG STATUS");
                try_show_binlog_status("SHOW MASTER STATUS");
                if (start_binlog_file_.empty())
                    start_binlog_pos_ = 4;
            } else {
                start_binlog_pos_ = 4;
            }
        }

        mysql_close(mysql_ptr);
        return Preflight::kOk;
    }

    // The listener thread is about to exit: say so, or online updates stop silently.
    static void log_listener_stop(const char* why, MYSQL* mysql) {
        fprintf(stderr,
                "MyVector: binlog listener stopped: %s%s%s. Online index updates "
                "(online=Y) are off until the component is reinstalled.\n",
                why, mysql ? ": " : "", mysql ? mysql_error(mysql) : "");
    }

    // Runs preflight_binlog_state() until it succeeds. Returns false if it
    // failed for good or the thread is asked to stop. At startup MySQL loads
    // the component before it accepts connections, so the first attempts fail.
    bool wait_for_preflight() {
        bool logged = false;
        while (!shutdown_binlog_thread_.load()) {
            Preflight r = preflight_binlog_state();
            if (r == Preflight::kOk) {
                if (logged)
                    fprintf(stderr, "MyVector: binlog listener connected.\n");
                return true;
            }
            if (r == Preflight::kFatal)
                return false;
            if (!logged) {
                fprintf(stderr,
                        "MyVector: waiting for the server to accept "
                        "connections before starting the binlog listener.\n");
                logged = true;
            }
            // Sleep 1 s in short steps so stop_binlog_monitoring() is not held up.
            for (int i = 0; i < 10 && !shutdown_binlog_thread_.load(); i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    }

    void persist_state_snapshot(const std::string& binlog_file,
                                size_t binlog_pos) {
        if (server_uuid_.empty() || binlog_file.empty() || binlog_pos == 0)
            return;
        BinlogState state;
        state.server_uuid = server_uuid_;
        state.binlog_file = binlog_file;
        state.binlog_pos = binlog_pos;
        {
            /* Between two transactions applied_ is exactly what precedes the
             * position; inside one it is not, and the next start re-reads the
             * file from its beginning instead. */
            std::lock_guard<std::mutex> l(gtid_mutex_);
            if (gtid_known_ && !in_trx_ && !applied_incomplete_) {
                state.has_gtids = true;
                state.gtids = applied_.toString();
            }
        }
        (void)persist_binlog_state(state);
    }

    void binlog_loop_fn(int num_q_threads) {
        {
            std::lock_guard<std::mutex> l(gtid_mutex_);
            listener_thread_id_ = std::this_thread::get_id();
            gtid_known_ = false;
            applied_incomplete_ = false;
            gtid_decode_warned_ = false;
        }
        struct PhaseReset {  // however the thread ends, loads stop asking it
            MyVectorBinlogServiceImpl* self;
            ~PhaseReset() {
                self->set_gtid_phase(GtidListenerState::kNotRunning);
                self->listener_exited_.store(true);
            }
        } phase_reset{this};
        if (!wait_for_preflight()) {
            secure_zero_string(conn_.password);
            return;
        }

        // Workers start once and survive reconnections; only shut down when
        // the entire binlog thread exits.
        worker_threads_.clear();
        worker_threads_.reserve(static_cast<size_t>(num_q_threads));
        gqueue_.resize(static_cast<size_t>(num_q_threads > 0 ? num_q_threads : 1));
        for (int i = 0; i < num_q_threads; i++) {
            worker_threads_.emplace_back([i]() {
                EventsQ& queue = gqueue_.shard(static_cast<size_t>(i));
                VectorIndexUpdateItem* item = nullptr;
                // Drain until the queue signals shutdown (returns nullptr).
                // Do NOT check shutdown_binlog_thread_ here — that would cause
                // workers to exit before draining queued DMLs on component stop.
                while (true) {
                    item = queue.dequeue();
                    if (!item) break;  // queue shutdown sentinel; exit worker
                    myvector_table_op(item->dbName_,
                                      item->tableName_,
                                      item->columnName_,
                                      item->pkid_,
                                      item->vec_,
                                      item->binlogFile_,
                                      item->binlogPos_,
                                      item->delete_,
                                      item->gtid_.get(),
                                      item->replay_);
                    delete item;
                    queue.mark_processed();
                }
            });
        }

        /* Kept across reconnections: a connection that drops between a table
         * map and its row events resumes at the row events, and without the
         * map they could not be read, while the transaction's GTID would still
         * be recorded as applied. */
        TableMapEvent tev;
        std::map<uint64_t, TableMapEvent> table_maps;  // by table id, see below
        uint64_t tev_id = ~0ULL;                       // the id tev is the map of
        bool password_cleared = false;
        bool reconnecting = false;
        int connect_attempts = 0;
        // Keep a local copy of the password so reconnects work after the
        // global config copy has been zeroed for security.
        std::string saved_password;

        // Outer reconnect loop: re-enters whenever the binlog fetch connection
        // drops (including MYSQL_OPT_READ_TIMEOUT firing).
        while (!shutdown_binlog_thread_.load()) {
            MYSQL mysql;

            auto close_binlog_mysql_conn = [&]() {
                if (binlog_mysql_conn_ == &mysql) {
                    mysql_close(&mysql);
                    binlog_mysql_conn_ = nullptr;
                }
            };

            if (!mysql_init(&mysql)) {
                break;
            }
            binlog_mysql_conn_ = &mysql;
            unsigned int read_timeout_sec = 1;
            mysql_options(&mysql, MYSQL_OPT_READ_TIMEOUT, &read_timeout_sec);
            /* In replicated mode the binlog holds the stored indexes' chunk
             * rows (RFC-005 4.10), one event each: up to the chunk size
             * settings allow, far above the client's default packet limit. */
            unsigned long max_packet = 1UL << 30;
            mysql_options(&mysql, MYSQL_OPT_MAX_ALLOWED_PACKET, &max_packet);

            std::string conn_host = conn_.host;
            std::string conn_user = conn_.user_id;
            std::string conn_password =
                password_cleared ? saved_password : conn_.password;
            if (!password_cleared)
                saved_password = conn_.password;
            std::string conn_socket = conn_.socket;
            std::string conn_port = conn_.port;
            if (!mysql_real_connect(
                    &mysql,
                    conn_host.c_str(),
                    conn_user.c_str(),
                    conn_password.c_str(),
                    NULL,
                    (conn_port.length() ? atoi(conn_port.c_str()) : 0),
                    conn_socket.c_str(),
                    CLIENT_IGNORE_SIGPIPE)) {
                secure_zero_string(conn_password);
                mysql_close(&mysql);
                binlog_mysql_conn_ = nullptr;
                std::this_thread::sleep_for(std::chrono::seconds(1));
                connect_attempts++;
                if (shutdown_binlog_thread_.load() || connect_attempts > 600) {
                    if (!shutdown_binlog_thread_.load())
                        log_listener_stop("cannot reconnect after 600 attempts", nullptr);
                    if (!password_cleared)
                        secure_zero_string(conn_.password);
                    break;
                }
                continue;
            }
            secure_zero_string(conn_password);
            if (!password_cleared) {
                secure_zero_string(conn_.password);
                password_cleared = true;
            }
            connect_attempts = 0;
            {
                std::lock_guard<std::mutex> lock(conn_ids_mutex_);
                if (conn_ids_.size() >= kMaxConnIds)
                    conn_ids_.erase(conn_ids_.begin());
                conn_ids_.push_back(mysql_thread_id(&mysql));
            }

            if (shutdown_binlog_thread_.load()) {
                close_binlog_mysql_conn();
                break;
            }

            std::string connected_uuid;
            if (!fetch_server_uuid(&mysql, &connected_uuid) ||
                (!server_uuid_.empty() && connected_uuid != server_uuid_)) {
                log_listener_stop(connected_uuid.empty()
                                      ? "cannot read the server UUID"
                                      : "connected to a different server (UUID changed)",
                                  &mysql);
                close_binlog_mysql_conn();
                break;
            }

            /* The heartbeat period (nanoseconds) makes the server send a
             * heartbeat event every 0.5 s while there is nothing new in the
             * binlog, so an idle server does not trip the 1 s read timeout
             * above and force a reconnect every second (#358; the plugin's
             * listener does the same since #166). */
            std::string initQuery =
                "SET @master_binlog_checksum = 'NONE', @source_binlog_checksum = "
                "'NONE', @net_read_timeout = 3000, @replica_net_timeout = 3000,"
                " @master_heartbeat_period = 500000000,"
                " @source_heartbeat_period = 500000000;";
            if (mysql_real_query(&mysql, initQuery.c_str(), initQuery.length())) {
                log_listener_stop("session setup query failed", &mysql);
                close_binlog_mysql_conn();
                break;
            }

            // Only open indexes on first connection; lazy discovery handles
            // tables seen for the first time on subsequent reconnects.
            if (!reconnecting) {
                /* Loads on other threads wait until the start is chosen. */
                set_gtid_phase(GtidListenerState::kStarting);
                OpenAllOnlineVectorIndexes(&mysql);
                // The saved stream position (binlog_state.json) can be past what an
                // index has on disk: indexes are saved at build and at binlog
                // rotation, not when the listener stops. Start from the oldest index
                // checkpoint so the rows applied after it are replayed into the index
                // just loaded (#190). myvector_table_op() skips events an index
                // already has, so starting earlier is safe.
                std::string ckpt_file;
                size_t ckpt_pos = 0;
                if (myvector_find_earliest_checkpoint(ckpt_file, ckpt_pos) &&
                    (start_binlog_file_.empty() || ckpt_file < start_binlog_file_ ||
                     (ckpt_file == start_binlog_file_ && ckpt_pos < start_binlog_pos_))) {
                    fprintf(stderr,
                            "MyVector: replaying the binlog from the oldest index "
                            "checkpoint (%s %zu).\n",
                            ckpt_file.c_str(), ckpt_pos);
                    start_binlog_file_ = ckpt_file;
                    start_binlog_pos_ = ckpt_pos;
                    start_gtids_valid_ = false;  // they were for the other position
                }
                choose_gtid_start(&mysql);
            } else if (restream_) {
                choose_gtid_start(&mysql, /* again = */ true);
            }

            std::string startbinlog = start_binlog_file_.empty()
                                          ? myvector_find_earliest_binlog_file()
                                          : start_binlog_file_;

            MYSQL_RPL rpl;
            memset(&rpl, 0, sizeof(rpl));
            rpl.file_name = NULL;
            if (startbinlog.length())
                rpl.file_name = startbinlog.c_str();
            rpl.start_position = start_binlog_pos_ ? start_binlog_pos_ : 4;
            rpl.server_id = g_binlog_server_id;
            if (mysql_binlog_open(&mysql, &rpl)) {
                log_listener_stop("cannot open the binlog stream", &mysql);
                fprintf(stderr, "MyVector: (binlog stream requested at %s %zu)\n",
                        startbinlog.c_str(), static_cast<size_t>(rpl.start_position));
                close_binlog_mysql_conn();
                break;
            }

            {
                std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
                currentBinlogFile = startbinlog;
                currentBinlogPos = rpl.start_position;
            }
            if (!reconnecting || restream_)
                set_gtid_phase(gtid_known_ ? GtidListenerState::kStreaming
                                           : GtidListenerState::kUnknown);

            reconnecting = false;
            restream_ = false;

            /* Whether the events now being sent carry a 4-byte CRC32 trailer.
             * @source_binlog_checksum='NONE' only covers events the dump thread
             * makes itself, like the first (fake) rotate of a connection. Rotate
             * events read from a binlog file keep the checksum that file's
             * FORMAT_DESCRIPTION_EVENT declares (CRC32 by default), as #168 found
             * for the plugin. Without stripping it, the next file's name got 4
             * garbage bytes, and the listener could not resume from it. */
            bool eventsHaveChecksum = false;
            while (!shutdown_binlog_thread_.load()) {
                maybe_checkpoint_gtid_indexes();
                maybe_serve_migrations();
                if (maybe_restream()) {
                    reconnecting = true;
                    break;
                }
                int fetch_rc = mysql_binlog_fetch(&mysql, &rpl);
                if (fetch_rc != 0) {
                    if (shutdown_binlog_thread_.load()) {
                        break;
                    }
                    // Any fetch error (timeout or lost connection): save the
                    // resume position and let the outer loop reconnect from it.
                    {
                        std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
                        if (!currentBinlogFile.empty()) {
                            start_binlog_file_ = currentBinlogFile;
                            start_binlog_pos_  = currentBinlogPos;
                        }
                    }
                    reconnecting = true;
                    break;
                }
#if MYSQL_VERSION_ID >= 80400
            using MyvectorLogEventType = mysql::binlog::event::Log_event_type;
            constexpr MyvectorLogEventType kRotateEvent = mysql::binlog::event::ROTATE_EVENT;
            constexpr MyvectorLogEventType kTableMapEvent = mysql::binlog::event::TABLE_MAP_EVENT;
            constexpr MyvectorLogEventType kWriteRowsEvent = mysql::binlog::event::WRITE_ROWS_EVENT;
            constexpr MyvectorLogEventType kUpdateRowsEvent = mysql::binlog::event::UPDATE_ROWS_EVENT;
            constexpr MyvectorLogEventType kDeleteRowsEvent = mysql::binlog::event::DELETE_ROWS_EVENT;
#else
            using MyvectorLogEventType = binary_log::Log_event_type;
            constexpr MyvectorLogEventType kRotateEvent = binary_log::ROTATE_EVENT;
            constexpr MyvectorLogEventType kTableMapEvent =
                binary_log::TABLE_MAP_EVENT;
            constexpr MyvectorLogEventType kWriteRowsEvent =
                binary_log::WRITE_ROWS_EVENT;
            constexpr MyvectorLogEventType kUpdateRowsEvent =
                binary_log::UPDATE_ROWS_EVENT;
            constexpr MyvectorLogEventType kDeleteRowsEvent =
                binary_log::DELETE_ROWS_EVENT;
#endif

            if (rpl.size == 0 || !rpl.buffer) {
                continue;
            }
            MyvectorLogEventType type = static_cast<MyvectorLogEventType>(
                rpl.buffer[1 + EVENT_TYPE_OFFSET]);
            unsigned long event_len = rpl.size - 1;
            const unsigned char* event_buf = rpl.buffer + 1;
            if (static_cast<int>(type) == 15) {  // FORMAT_DESCRIPTION_EVENT
                // The checksum algorithm byte precedes the 4 checksum bytes at
                // the end of the FDE: 0 = OFF, 1 = CRC32.
                eventsHaveChecksum =
                    (event_len > 5 && event_buf[event_len - 5] == 1);
            }
            {
                /* Transaction boundaries (RFC-005 Phase 1b). A transaction
                 * starts at its GTID event (33; 42 with a tag; 34 without a
                 * GTID). It has been read to the end at its XID (16) or
                 * XA_PREPARE (38), at a heartbeat (27, 41: the server has nothing more to
                 * send, and it writes a transaction to the binlog whole), at a
                 * rotate read from the file (its timestamp is not 0; the one
                 * the server makes up at each connection has 0 and can arrive
                 * mid-transaction), and when the next GTID event arrives.
                 * A statement logged as one query event (DDL) is complete with
                 * that event: it is the first event after the GTID and neither
                 * BEGIN nor XA START. (CREATE TABLE ... SELECT has row events
                 * after such a query; they still carry its GTID, and no index
                 * can exist yet on the table being created.) */
                const int t = static_cast<int>(type);
                if (t == 33 || t == 34 || t == 42) {
                    begin_transaction(t, event_buf, event_len);
                    first_after_gtid_ = true;
                } else if (t == 40) {
                    /* A compressed transaction (binlog_transaction_compression):
                     * its row events are inside this one event, which the
                     * listener can't read. Never record it as applied: an
                     * index that needs it must not resume past it. */
                    skip_transaction();
                } else if (t == 16 || t == 38 || t == 27 || t == 41) {
                    end_transaction();
                } else if (type == kRotateEvent && event_len >= 4) {
                    uint32_t when = 0;
                    memcpy(&when, event_buf, 4);
                    if (when != 0)
                        end_transaction();
                } else if (t == 2 && first_after_gtid_) {
                    std::string qdb, qtext;
                    if (parse_query_event(event_buf, event_len,
                                          eventsHaveChecksum &&
                                              hasCrc32Trailer(event_buf, event_len),
                                          qdb, qtext) &&
                        strcasecmp(qtext.c_str(), "BEGIN") != 0 &&
                        strncasecmp(qtext.c_str(), "XA START", 8) != 0) {
                        /* The DROP handling below needs the GTID: it reads
                         * item_gtid_, which stays until the next GTID event. */
                        end_transaction();
                    }
                }
                if (t != 4 && t != 15 && t != 27 && t != 35 && t != 41 && t != 33 &&
                    t != 34 && t != 42)
                    first_after_gtid_ = false;
            }
            if (type == kRotateEvent) {
                if (currentBinlogFile.length()) {
                    FlushOnlineVectorIndexes();
                }
                {
                    std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
                    parseRotateEvent(event_buf,
                                     event_len,
                                     currentBinlogFile,
                                     currentBinlogPos,
                                     eventsHaveChecksum &&
                                         hasCrc32Trailer(event_buf, event_len));
                    persist_state_snapshot(currentBinlogFile,
                                           currentBinlogPos);
                }
                continue;
            }
            {
                // Use next_pos from the event header (bytes 13-16) rather than
                // adding event_len, but skip this update for FORMAT_DESCRIPTION_EVENT
                // (type=15). MySQL 8.4 sends FDE at reconnect with a non-zero
                // next_log_pos pointing past the current end of file; using that
                // value pushes currentBinlogPos beyond EOF, causing mysql_binlog_fetch
                // to time out immediately on every reconnect (infinite crash loop).
                const bool is_fde = (static_cast<int>(type) == 15);
                uint32_t next_pos_hdr = 0;
                if (!is_fde && event_len >= 17)
                    memcpy(&next_pos_hdr, &event_buf[13], 4);
                std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
                if (next_pos_hdr != 0)
                    currentBinlogPos = static_cast<size_t>(next_pos_hdr);
            }
            // DROP TABLE / DROP DATABASE: forget the dropped tables' online
            // registrations and drop their indexes, so a table recreated under the
            // same name is discovered afresh instead of feeding the old graph
            // (#283, #285). Done outside binlog_stream_mutex_: closing an index
            // waits for the worker threads that are using it.
            if (static_cast<int>(type) == 2) {  // QUERY_EVENT
                std::string qdb, qtext;
                std::vector<std::pair<std::string, std::string>> drops;
                const bool parsed = parse_query_event(event_buf, event_len,
                                                      eventsHaveChecksum &&
                                                          hasCrc32Trailer(event_buf, event_len),
                                                      qdb, qtext);
                /* A statement, as opposed to the BEGIN or COMMIT around row
                 * events: DDL, or a change logged in statement format. */
                if (!parsed || (strcasecmp(qtext.c_str(), "BEGIN") != 0 &&
                                strcasecmp(qtext.c_str(), "COMMIT") != 0))
                    user_change_since_ckpt_ = true;
                if (parsed && parse_drop_statement(qdb, qtext, drops)) {
                    std::string file;
                    size_t pos = 0;
                    {
                        std::lock_guard<std::mutex> lk(binlog_stream_mutex_);
                        file = currentBinlogFile;
                        pos = currentBinlogPos;
                    }
                    for (const auto& d : drops)
                        myvector_evict_dropped(d.first, d.second, file, pos,
                                               item_gtid_.get());
                    // Stale registrations: those whose online index is not open.
                    // Openness is read without binlog_stream_mutex_ held (the
                    // build path takes an index lock and then that mutex, so
                    // don't take them the other way round), so remember each
                    // candidate's generation: a column (re-)registered after this
                    // snapshot -- e.g. by a BUILD that finished meanwhile -- has
                    // a newer generation and is kept (#286 review).
                    std::set<std::pair<std::string, uint64_t>> stale;
                    {
                        std::vector<std::pair<std::string, uint64_t>> candidates;
                        {
                            std::lock_guard<std::mutex> lk(binlog_stream_mutex_);
                            for (const auto& reg : g_OnlineVectorIndexes)
                                for (const auto& c : reg.second)
                                    candidates.emplace_back(
                                        reg.first + "." + c.vectorColumn,
                                        c.generation);
                        }
                        for (const auto& cand : candidates)
                            if (!myvector_online_index_is_open(cand.first))
                                stale.insert(cand);
                    }
                    std::lock_guard<std::mutex> lk(binlog_stream_mutex_);
                    for (const auto& d : drops) {
                        const std::string prefix =
                            d.second.empty() ? d.first + "." : d.first + "." + d.second;
                        auto matches = [&](const std::string& key) {
                            return d.second.empty()
                                       ? key.compare(0, prefix.size(), prefix) == 0
                                       : key == prefix;
                        };
                        for (auto it = g_NonOnlineTables.begin();
                             it != g_NonOnlineTables.end();)
                            it = matches(*it) ? g_NonOnlineTables.erase(it) : std::next(it);
                        // Per column, drop exactly the registrations found stale
                        // above (same name and generation). A column whose online
                        // index is still open was rebuilt after this DROP, on the
                        // recreated table, and its build re-registered it with the
                        // new table's positions: it stays.
                        for (auto it = g_OnlineVectorIndexes.begin();
                             it != g_OnlineVectorIndexes.end();) {
                            if (!matches(it->first)) {
                                ++it;
                                continue;
                            }
                            auto& cols = it->second;
                            const std::string table = it->first;
                            cols.erase(std::remove_if(
                                           cols.begin(), cols.end(),
                                           [&](const VectorIndexColumnInfo& c) {
                                               return stale.count(
                                                   {table + "." + c.vectorColumn,
                                                    c.generation}) > 0;
                                           }),
                                       cols.end());
                            it = cols.empty() ? g_OnlineVectorIndexes.erase(it)
                                              : std::next(it);
                        }
                    }
                }
                continue;
            }
            // Lazy discovery: when a TABLE_MAP_EVENT names a table we haven't seen,
            // query INFORMATION_SCHEMA outside the mutex (avoids recursive lock with
            // BuildMyVectorIndexSQL which also acquires binlog_stream_mutex_) and
            // register any online MYVECTOR columns found.
            if (type == kTableMapEvent) {
                std::string peekDb, peekTbl;
                /* The myvector schema holds the stored indexes themselves: in
                 * replicated mode their rows pass here, on the writer and on
                 * every server that logs what it replicates (RFC-005 4.10).
                 * Never a table with a vector column to follow. */
                const bool peeked = peek_table_name(event_buf, event_len, peekDb, peekTbl);
                const bool stored = peeked && peekDb == "myvector" &&
                                    (peekTbl == "index_meta" || peekTbl == "index_vectors" ||
                                     peekTbl == "index_links" || peekTbl == "index_upper");
                if (!stored)
                    user_change_since_ckpt_ = true;
                if (peeked && !stored) {
                    std::string peekKey = peekDb + "." + peekTbl;
                    bool known = false;
                    {
                        std::lock_guard<std::mutex> lk(binlog_stream_mutex_);
                        known = g_OnlineVectorIndexes.count(peekKey) > 0;
                    }
                    if (!known && !g_NonOnlineTables.count(peekKey)) {
                        auto newCols = discoverOnlineColumns(peekDb, peekTbl);
                        if (newCols.empty()) {
                            g_NonOnlineTables.insert(peekKey);
                        } else {
                            std::lock_guard<std::mutex> lk(binlog_stream_mutex_);
                            auto& cols = g_OnlineVectorIndexes[peekKey];
                            for (auto vc : newCols) {
                                auto it = std::find_if(
                                    cols.begin(), cols.end(),
                                    [&](const VectorIndexColumnInfo& c) {
                                        return c.vectorColumn == vc.vectorColumn;
                                    });
                                if (it == cols.end()) {
                                    vc.generation = ++g_registrationGen;
                                    cols.push_back(vc);
                                }
                            }
                        }
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(binlog_stream_mutex_);
                if (type == kTableMapEvent) {
                    parseTableMapEvent(event_buf, event_len, tev);
                    /* A statement that changes several tables logs all their
                     * maps before the first row event, so the last map read is
                     * not always the one a row event belongs to: keep them by
                     * table id. */
                    if (event_len >= EVENT_HEADER_LENGTH + 6) {
                        if (table_maps.size() >= 256)
                            table_maps.clear();
                        tev_id = read_table_id_6(&event_buf[EVENT_HEADER_LENGTH]);
                        table_maps[tev_id] = tev;
                    }
                } else if (type == kWriteRowsEvent || type == kUpdateRowsEvent ||
                           type == kDeleteRowsEvent) {
                    if (g_OnlineVectorIndexes.empty())
                        continue;
                    if (event_len >= EVENT_HEADER_LENGTH + 6) {
                        uint64_t id = read_table_id_6(&event_buf[EVENT_HEADER_LENGTH]);
                        auto mit = table_maps.find(id);
                        if (id != tev_id && mit != table_maps.end()) {
                            tev = mit->second;
                            tev_id = id;
                        }
                    }
                    const RowsEventKind kind =
                        type == kWriteRowsEvent    ? RowsEventKind::kWrite
                        : type == kUpdateRowsEvent ? RowsEventKind::kUpdate
                                                   : RowsEventKind::kDelete;
                    std::string key = tev.dbName + "." + tev.tableName;
                    auto kit = g_OnlineVectorIndexes.find(key);
                    if (kit == g_OnlineVectorIndexes.end())
                        continue;
                    std::string binlog_file = currentBinlogFile;
                    size_t binlog_pos = currentBinlogPos;
                    /* Read before, if the stream was started again and has
                     * not come to where it was (see maybe_restream()). */
                    bool replay = false;
                    if (!replay_file_.empty()) {
                        replay = !isAfter(binlog_file, binlog_pos, replay_file_, replay_pos_);
                        if (!replay)
                            replay_file_.clear();
                    }
                    // One parseRowsEvent call per vector column on this table.
                    for (const auto& ci : kit->second) {
                        std::vector<VectorIndexUpdateItem*> updates;
                        parseRowsEvent(event_buf,
                                       event_len,
                                       tev,
                                       static_cast<unsigned int>(ci.idColumnPosition - 1),
                                       static_cast<unsigned int>(ci.vecColumnPosition - 1),
                                       ci.vectorColumn,
                                       binlog_file,
                                       binlog_pos,
                                       kind,
                                       eventsHaveChecksum,
                                       updates);
                        for (auto item : updates) {
                            item->gtid_ = item_gtid_;
                            item->replay_ = replay;
                            gqueue_.enqueue(item);
                        }
                    }
                }
            }
        }
            // Inner loop exited. Close the binlog stream and connection.
            mysql_binlog_close(&mysql, &rpl);
            close_binlog_mysql_conn();

            if (!reconnecting) break;

            // Brief pause before reconnecting to avoid tight-loop on failure.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }  // end outer reconnect loop

        secure_zero_string(saved_password);
        gqueue_.request_shutdown();  /* ensure workers unblock on final exit */
        for (auto& t : worker_threads_) {
            if (t.joinable())
                t.join();
        }
        worker_threads_.clear();
    }
};

static MyVectorBinlogServiceImpl& binlog_service_impl() {
  static MyVectorBinlogServiceImpl impl;
  return impl;
}

MyVectorBinlogService& get_binlog_service() { return binlog_service_impl(); }

static GtidListenerState listener_gtid_state(MyVectorGtidSet* seen) {
  return binlog_service_impl().gtid_state(seen);
}

static void listener_conn_ids(std::vector<unsigned long>* ids) {
  binlog_service_impl().conn_ids(ids);
}

static bool listener_off(std::string* why, std::string* brief) {
  return binlog_service_impl().off(why, brief);
}

SERVICE_REGISTRATION(myvector_binlog_service, &get_binlog_service());

} // namespace myvector_component
