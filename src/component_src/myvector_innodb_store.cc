/*
   Copyright (c) 2024 - p3io.in / shiyer22@gmail.com

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.
*/

#include "myvector_innodb_store.h"
#include "myvector_index_store.h"

#include <mysql/components/component_implementation.h>
#include <mysql/components/services/mysql_command_services.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <algorithm>
#include <map>
#include <set>
#include <system_error>
#include <thread>
#include <zlib.h>

#include "myvector_log.h"

REQUIRES_SERVICE_PLACEHOLDER(mysql_command_factory);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_options);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_query);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_query_result);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_field_info);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_error_info);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_thread);

namespace myvector_store {

namespace {

constexpr char kStoreUser[] = "mysql.myvector";
constexpr char kStoreHost[] = "localhost";

std::string session_error(MYSQL_H h) {
    unsigned int no = 0;
    char buf[512] = "";  // sql_error copies into the caller's buffer before 26.10
    char* msg = buf;
    mysql_service_mysql_command_error_info->sql_errno(h, &no);
    mysql_service_mysql_command_error_info->sql_error(h, &msg);
    return "error " + std::to_string(no) + ": " + (msg ? msg : "");
}

class LocalSession : public Session {
public:
    explicit LocalSession(MYSQL_H h) : m_h(h) {}

    bool exec(const std::string& sql, std::string* err) override {
        m_affected = 0;
        if (mysql_service_mysql_command_query->query(m_h, sql.data(), sql.size())) {
            if (err) *err = session_error(m_h);
            return false;
        }
        /* Read before drain(): on 26.10, draining resets the count. */
        uint64_t rows = 0;
        if (!mysql_service_mysql_command_query->affected_rows(m_h, &rows))
            m_affected = rows;
        drain();
        return true;
    }

    bool query(const std::string& sql, const std::function<bool(const Row&)>& on_row,
               std::string* err) override {
        if (mysql_service_mysql_command_query->query(m_h, sql.data(), sql.size())) {
            if (err) *err = session_error(m_h);
            return false;
        }
        MYSQL_RES_H res = nullptr;
        if (mysql_service_mysql_command_query_result->store_result(m_h, &res) ||
            res == nullptr) {
            if (err) *err = "query returned no result set";
            drain();
            return false;
        }
        unsigned int n = 0;
        mysql_service_mysql_command_field_info->num_fields(res, &n);
        MYSQL_ROW_H row = nullptr;
        ulong* lengths = nullptr;
        Row r;
        bool keep = true;
        try {
            while (keep && !mysql_service_mysql_command_query_result->fetch_row(res, &row) &&
                   row != nullptr) {
                mysql_service_mysql_command_query_result->fetch_lengths(res, &lengths);
                r.cols.assign(n, std::string());
                r.is_null.assign(n, false);
                for (unsigned int i = 0; i < n; i++) {
                    if (row[i] == nullptr)
                        r.is_null[i] = true;
                    else
                        r.cols[i].assign(row[i], lengths ? lengths[i] : strlen(row[i]));
                }
                keep = on_row(r);
            }
        } catch (...) {
            mysql_service_mysql_command_query_result->free_result(res);
            drain();
            throw;
        }
        mysql_service_mysql_command_query_result->free_result(res);
        drain();
        return true;
    }

    unsigned long long affected_rows() override { return m_affected; }

private:
    /* Discard any further result sets so the session is ready for the next
     * statement. */
    void drain() {
        while (mysql_service_mysql_command_query_result->next_result(m_h) == 0) {
            MYSQL_RES_H more = nullptr;
            if (!mysql_service_mysql_command_query_result->store_result(m_h, &more) && more)
                mysql_service_mysql_command_query_result->free_result(more);
        }
    }

    MYSQL_H m_h;
    unsigned long long m_affected = 0;  ///< rows changed by the last exec()
};

/* The storage thread: runs queued jobs one at a time. */
class StoreThread {
public:
    bool start() {
        std::lock_guard<std::mutex> l(m_mutex);
        if (m_running)
            return true;
        m_stop = false;
        try {
            m_thread = std::thread([this] { loop(); });
        } catch (const std::system_error& e) {
            MYVEC_LOG_ERROR("MyVector storage thread could not start: %s", e.what());
            return false;  // the component init fails instead of mysqld
        }
        m_running = true;
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> l(m_mutex);
            if (!m_running)
                return;
            m_stop = true;
        }
        m_cv.notify_all();
        m_thread.join();
        std::lock_guard<std::mutex> l(m_mutex);
        m_running = false;
    }

    /* Queue job and wait for it. False if the thread isn't running. */
    bool submit(std::function<void()> job) {
        std::packaged_task<void()> task(std::move(job));
        std::future<void> done = task.get_future();
        {
            std::lock_guard<std::mutex> l(m_mutex);
            if (!m_running || m_stop)
                return false;
            m_jobs.push_back(std::move(task));
        }
        m_cv.notify_one();
        done.wait();
        return true;
    }

private:
    void loop() {
        /* Sessions opened on this thread need it set up for the session
         * service, as component_mcp's workers do. */
        bool thread_ok = !mysql_service_mysql_command_thread->init();
        if (!thread_ok)
            MYVEC_LOG_ERROR("MyVector storage thread: session service init failed");
        for (;;) {
            std::packaged_task<void()> job;
            {
                std::unique_lock<std::mutex> l(m_mutex);
                m_cv.wait(l, [this] { return m_stop || !m_jobs.empty(); });
                if (m_jobs.empty())
                    break;  // stopping, nothing left to do
                job = std::move(m_jobs.front());
                m_jobs.pop_front();
            }
            job();
        }
        if (thread_ok)
            mysql_service_mysql_command_thread->end();
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::packaged_task<void()>> m_jobs;
    std::thread m_thread;
    bool m_running = false;
    bool m_stop = false;
};

StoreThread g_thread;

}  // namespace

/* Whether a storage session has opened in this process: if one has, the
 * internal account exists, and a later failure to open one is an error, not
 * a server where InnoDB storage was never set up. */
static std::atomic<bool> g_session_opened{false};

bool start() { return g_thread.start(); }

void stop() { g_thread.stop(); }

bool run(const std::function<bool(Session&, std::string*)>& fn, std::string* err) {
    bool ok = false;
    std::string e;
    bool submitted = g_thread.submit([&] {
        MYSQL_H h = nullptr;
        if (mysql_service_mysql_command_factory->init(&h) || h == nullptr) {
            e = "could not create a storage session";
            return;
        }
        if (mysql_service_mysql_command_options->set(h, MYSQL_COMMAND_PROTOCOL, "local") ||
            mysql_service_mysql_command_options->set(h, MYSQL_COMMAND_USER_NAME, kStoreUser) ||
            mysql_service_mysql_command_options->set(h, MYSQL_COMMAND_HOST_NAME, kStoreHost) ||
            mysql_service_mysql_command_factory->connect(h)) {
            e = "could not open a storage session as 'mysql.myvector'@'localhost' (" +
                session_error(h) +
                "); was sql/myvector_install_component.sql run?";
            mysql_service_mysql_command_factory->close(h);
            return;
        }
        g_session_opened = true;
        LocalSession s(h);
        try {
            ok = fn(s, &e);
        } catch (const std::exception& ex) {
            ok = false;
            e = std::string("storage error: ") + ex.what();
        } catch (...) {
            ok = false;
            e = "storage error";
        }
        mysql_service_mysql_command_factory->close(h);  // also rolls back
    });
    if (!submitted)
        e = "the MyVector storage thread is not running";
    if (!ok && err)
        *err = e;
    return ok;
}

std::string hex(const char* data, size_t len) {
    static const char digits[] = "0123456789ABCDEF";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        out[2 * i] = digits[c >> 4];
        out[2 * i + 1] = digits[c & 0x0F];
    }
    return out;
}

bool unhex(const std::string& s, std::string* out) {
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    if (s.size() % 2 != 0)
        return false;
    out->resize(s.size() / 2);
    for (size_t i = 0; i < out->size(); i++) {
        int hi = val(s[2 * i]), lo = val(s[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        (*out)[i] = static_cast<char>((hi << 4) | lo);
    }
    return true;
}

/* ---- storage=innodb indexes (RFC-005 Phase 1a) ---------------------------- */

namespace {

/* index_meta.format_version: which mode stored the generation (RFC-005 4.10).
 * The rows are laid out the same; what differs is who else has them. Rows of
 * format 1 were written with sql_log_bin = 0 and exist on this server only;
 * rows of format 2 went through the binlog. */
constexpr int kFormatStandalone = 1;
constexpr int kFormatReplicated = 2;
std::atomic<bool> g_replicated{false};
int own_format() { return g_replicated ? kFormatReplicated : kFormatStandalone; }
constexpr size_t kVecChunkTarget = 4u << 20;    // RFC-005 D5: the defaults
constexpr size_t kLinkChunkTarget = 256u << 10;
std::atomic<size_t> g_vec_chunk_target{kVecChunkTarget};
std::atomic<size_t> g_lnk_chunk_target{kLinkChunkTarget};
constexpr size_t kTxnBytes = 64u << 20;         // RFC-005 D9
constexpr size_t kStatementOverhead = 64u << 10;
constexpr size_t kLoadBatchBytes = 64u << 20;   // per SELECT while loading
constexpr size_t kChunkBatchBytes = 1u << 20;   // text of one INSERT of small chunks
constexpr int kDeleteBatch = 1000;

unsigned int crc(const std::string& d) {
    return (unsigned int)crc32(0L, reinterpret_cast<const Bytef*>(d.data()),
                               (uInt)d.size());
}

std::string lit(const std::string& bytes) {
    return "X'" + hex(bytes.data(), bytes.size()) + "'";
}

/* index_meta lookup by the name's hash; the stored name is compared byte for
 * byte afterwards (RFC-005 4.2). */
std::string by_name(const std::string& name) {
    return "name_sha256 = UNHEX(SHA2(" + lit(name) + ", 256))";
}

bool scalar(Session& s, const std::string& sql, std::string* out, std::string* err) {
    bool got = false;
    if (!s.query(sql,
                 [&](const Row& r) {
                     got = true;
                     *out = r.is_null[0] ? "" : r.cols[0];
                     return false;
                 },
                 err))
        return false;
    if (!got)
        *out = "";
    return true;
}

/* Start a transaction that writes rows of index I (its index_id): only the
 * server index_meta.writer_uuid names may (RFC-005 4.10, D10). The shared lock
 * on the header row lasts until the transaction ends, so the role can't
 * change under it. False, with nothing written, if this server is not the
 * writer. */
const char kNotWriter[] = "this server is not the index's writer (index_meta.writer_uuid)";
bool begin_write(Session& s, const std::string& I, std::string* e) {
    if (!s.exec("START TRANSACTION", e))
        return false;
    std::string got;
    if (!scalar(s,
                "SELECT index_id FROM myvector.index_meta WHERE index_id = " + I +
                    " AND writer_uuid = @@server_uuid FOR SHARE",
                &got, e)) {
        s.exec("ROLLBACK", nullptr);
        return false;
    }
    if (got.empty()) {
        s.exec("ROLLBACK", nullptr);
        *e = kNotWriter;
        return false;
    }
    return true;
}

/* One statement in a transaction of its own that begin_write() allows.
 * *affected: the rows it changed. */
bool write_one(Session& s, const std::string& I, const std::string& sql,
               unsigned long long* affected, std::string* e) {
    if (!begin_write(s, I, e))
        return false;
    if (!s.exec(sql, e)) {
        s.exec("ROLLBACK", nullptr);
        return false;
    }
    if (affected)
        *affected = s.affected_rows();
    return s.exec("COMMIT", e);
}

/* DELETE rows of index I in small batches, each its own transaction. With
 * guard, each is one begin_write() allows; without, the caller has decided
 * that the rows are this server's to delete. */
bool delete_batched(Session& s, const std::string& I, const std::string& table,
                    const std::string& where, std::string* err, bool guard = true) {
    const std::string sql = "DELETE FROM myvector." + table + " WHERE " + where + " LIMIT " +
                            std::to_string(kDeleteBatch);
    for (;;) {
        unsigned long long n = 0;
        if (guard) {
            if (!write_one(s, I, sql, &n, err))
                return false;
        } else {
            if (!s.exec(sql, err))
                return false;
            n = s.affected_rows();
        }
        /* Another batch only when this one was full: a count that is not
         * exactly the batch size, however odd, ends the loop. */
        if (n != (unsigned long long)kDeleteBatch)
            return true;
    }
}

bool session_setup(Session& s, std::string* err) {
    /* Lock waits are bounded: the caller's own session may hold a lock on a
     * myvector table (LOCK TABLES, an open transaction) while it waits for this
     * thread, and the default metadata lock wait is a year. */
    /* A default schema: the multi-table DELETE of a checkpoint's cleanup
     * names its target by alias, which is resolved in the default schema. */
    /* Standalone mode: the rows stay on this server. Replicated mode (4.10):
     * they are logged, and a delete logs the row's key, not the blob it
     * deletes. Session-only: MyVector's listener needs full row images of
     * user tables. */
    return s.exec("USE myvector", err) &&
           s.exec(g_replicated ? "SET SESSION binlog_row_image = 'MINIMAL'"
                               : "SET SESSION sql_log_bin = 0",
                  err) &&
           s.exec("SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ", err) &&
           s.exec("SET SESSION autocommit = 1", err) &&
           s.exec("SET SESSION lock_wait_timeout = 120", err) &&
           s.exec("SET SESSION innodb_lock_wait_timeout = 120", err);
}

/* How server_problem()'s refusal of a Group Replication member begins: a
 * rule, not a failure to read the storage (load_in() tells them apart). Short
 * enough for MYVECTOR_INDEX_LOAD to print whole. */
const char kGroupRefusal[] =
    "myvector_index_replication=ON does not support Group Replication yet";

/* writes: the caller is about to write index rows. In standalone mode every
 * use of a stored index does (a load makes this server its writer), so a
 * read-only server is refused outright; in replicated mode a read-only server
 * loads and follows what the writer stores. */
std::string server_problem(Session& s, bool writes, bool logged = true) {
    std::string err;
    std::string gtid, ro, sro;
    if (!scalar(s, "SELECT @@GLOBAL.gtid_mode", &gtid, &err) ||
        !scalar(s, "SELECT @@GLOBAL.read_only", &ro, &err) ||
        !scalar(s, "SELECT @@GLOBAL.super_read_only", &sro, &err))
        return "could not read server settings: " + err;
    if (gtid != "ON")
        return "storage=innodb needs gtid_mode=ON (it is " + gtid + ")";
    if (!g_replicated) {
        if (ro == "1" || sro == "1")
            return std::string("storage=innodb can't be used while ") +
                   (sro == "1" ? "super_read_only" : "read_only") +
                   " is on (RFC-005 D13); use storage=file on this server";
        return "";
    }
    /* Replicated mode has no Group Replication support yet (RFC-005 4.10: the
     * primary's claim of writer_uuid after a primary change, the refusal in
     * multi-primary mode). Without it the indexes of a group would stop being
     * checkpointed at the first primary change, with nothing to say so; so a
     * member of a group is refused here, for reads too, whatever its role. A
     * server that has the plugin but has not started it is OFFLINE. */
    std::string member;
    if (!scalar(s,
                "SELECT MEMBER_STATE FROM performance_schema.replication_group_members "
                "WHERE MEMBER_ID = @@GLOBAL.server_uuid AND MEMBER_STATE <> 'OFFLINE' "
                "LIMIT 1",
                &member, &err))
        return "this server's Group Replication state could not be read (" + err +
               "); run sql/myvector_install_component.sql again";
    if (!member.empty())
        return std::string(kGroupRefusal) + " (this member is " + member +
               "); use storage=file for new indexes (see docs/usage.md)";
    if (!writes)
        return "";
    if (ro == "1" || sro == "1")
        return std::string("this server is read-only (") +
               (sro == "1" ? "super_read_only" : "read_only") +
               "): it can't write index rows";
    if (!logged)
        return "";  // rows only this server has: deleted with sql_log_bin = 0
    /* Statements that name @@server_uuid must reach the replicas as rows.
     * A server without the variable logs rows only. */
    std::string fmt, ignore;
    if (scalar(s, "SELECT @@SESSION.binlog_format", &fmt, &ignore) && !fmt.empty() &&
        fmt != "ROW")
        return "myvector_index_replication=ON needs binlog_format=ROW (it is " + fmt + ")";
    return "";
}

/* Replication channels configured on this server, Group Replication's own
 * left out (RFC-005 4.10). */
bool channel_count(Session& s, long long* n, std::string* e) {
    std::string v, qe;
    if (!scalar(s,
                "SELECT COUNT(*) FROM performance_schema.replication_connection_configuration "
                "WHERE HOST <> '' AND CHANNEL_NAME NOT IN ('group_replication_applier', "
                "'group_replication_recovery')",
                &v, &qe) ||
        v.empty()) {
        *e = "this server's replication channels could not be read (" + qe +
             "); run sql/myvector_install_component.sql again";
        return false;
    }
    *n = std::stoll(v);
    return true;
}

/* The header row of an index, as far as the mode and writer rules need it. */
/* A row whose chunks may be read as an index: 'active', and in replicated
 * mode 'migrating_to_file' too, which is a complete index kept for the
 * followers to export (RFC-005 4.11). */
bool readable_state(const std::string& state) {
    return state == "active" || (g_replicated && state == "migrating_to_file");
}

struct MetaRow {
    bool found = false;
    bool name_matches = false;
    std::string id, generation, state, writer_uuid;
    int format = 0;
    bool writer = false;  ///< writer_uuid is this server
};

bool read_meta(Session& s, const std::string& name, bool for_update, MetaRow* m,
               std::string* e) {
    *m = MetaRow();
    return s.query(
        "SELECT index_id, generation, HEX(index_name), format_version, state, "
        "writer_uuid = @@server_uuid, writer_uuid FROM myvector.index_meta WHERE " +
            by_name(name) + (for_update ? " FOR UPDATE" : ""),
        [&](const Row& r) {
            m->found = true;
            m->id = r.cols[0];
            m->generation = r.cols[1];
            m->name_matches = r.cols[2] == hex(name.data(), name.size());
            m->format = std::stoi(r.cols[3]);
            m->state = r.cols[4];
            m->writer = r.cols[5] == "1";
            m->writer_uuid = r.cols[6];
            return false;
        },
        e);
}

/* Why this server may not write the rows of the index m describes, or "".
 * False if that could not be decided (*e). The rules of RFC-005 4.10:
 * - replicated mode: only the writer writes; rows stored in standalone mode
 *   are this server's own and are replaced, never logged, by a build; a
 *   server that is a replica creates no rows;
 * - standalone mode: rows stored in replicated mode belong to a topology and
 *   are left alone, except a tombstone, which holds no data. */
bool mode_problem(Session& s, const MetaRow& m, IndexStore::Write what, std::string* problem,
                  std::string* e) {
    problem->clear();
    const bool local = !m.found || m.format == kFormatStandalone;
    if (g_replicated) {
        if (!local) {
            if (!m.writer)
                *problem = "this server follows " + m.writer_uuid +
                           " for this index; run this on that server";
            return true;
        }
        if (what == IndexStore::Write::Drop)
            return true;  // nothing, or rows no other server has
        long long channels = 0;
        if (!channel_count(s, &channels, e))
            return false;
        if (channels > 0)
            *problem = "this server is a replica: with myvector_index_replication=ON an "
                       "index is built on the primary";
        return true;
    }
    if (m.found && m.format == kFormatReplicated) {
        if (m.state != "dropped")
            *problem = "it was stored in replicated mode (writer " + m.writer_uuid +
                       "); set myvector_index_replication=ON here";
        /* Its tombstone is on every server of that topology too: a row made
         * here in its place, and later made anew in replicated mode, would
         * meet the tombstone on the replicas as a duplicate key. */
        else if (what != IndexStore::Write::Drop)
            *problem = "it was dropped in replicated mode, and its row is kept on every "
                       "server; set myvector_index_replication=ON here to build it again";
    }
    return true;
}

/* Statement and row size limits from max_allowed_packet: a dumped row (blobs
 * doubled by --hex-blob) and an INSERT with a hex literal must fit in one
 * statement (RFC-005 4.3). */
struct Limits {
    size_t map = 0;         // max_allowed_packet
    std::string map_s;
    size_t row_limit = 0;   // largest blob in one row
    size_t stmt_limit = 0;  // largest statement text
};

bool read_limits(Session& s, Limits* lim, std::string* e) {
    if (!scalar(s, "SELECT @@GLOBAL.max_allowed_packet", &lim->map_s, e))
        return false;
    lim->map = std::stoull(lim->map_s);
    lim->row_limit = lim->map > kStatementOverhead ? (lim->map - kStatementOverhead) / 2 : 0;
    lim->stmt_limit = lim->map > kStatementOverhead ? lim->map - kStatementOverhead : 0;
    return true;
}

/* Rows written in bounded transactions (RFC-005 D9). */
struct Writer {
    Session& s;
    std::string* e;
    std::string I;     // the index written: every transaction is one begin_write() allows
    size_t txn = 0;    // bytes in the open transaction
    size_t rows = 0;   // rows written
    size_t bytes = 0;  // bytes written in all

    bool put(const std::string& sql, size_t bytes, size_t nrows = 1) {
        /* Commit first if this write would take the transaction past the
         * limit (a single write larger than the limit goes alone). */
        if (txn > 0 && txn + bytes > kTxnBytes && !commit())
            return false;
        if (txn == 0 && !begin_write(s, I, e))
            return false;
        if (!s.exec(sql, e))
            return false;
        txn += bytes;
        this->bytes += bytes;
        rows += nrows;
        if (txn >= kTxnBytes) {
            txn = 0;
            return s.exec("COMMIT", e);
        }
        return true;
    }
    bool commit() {
        if (txn == 0)
            return true;
        txn = 0;
        return s.exec("COMMIT", e);
    }
};

/* Rows of one table go in multi-row INSERTs: a statement is closed when its
 * text (hex literals and syntax included) would pass `cap`, or its rows the
 * transaction limit. A row larger than that goes in a statement of its own. */
struct RowBatch {
    Writer& w;
    std::string insert;      // "INSERT INTO myvector.<table> VALUES "
    std::string row_prefix;  // "(index_id, generation, "
    std::string version;
    size_t cap;              // statement text limit
    std::string batch;
    size_t batch_bytes = 0;  // raw blob bytes, for the transaction size
    size_t batch_rows = 0;

    bool flush() {
        if (batch.empty())
            return true;
        bool ok = w.put(insert + batch, batch_bytes, batch_rows);
        batch.clear();
        batch_bytes = 0;
        batch_rows = 0;
        return ok;
    }
    bool add(size_t id, const std::string& d) {
        std::string row = row_prefix + std::to_string(id) + ", " + version + ", " + lit(d) +
                          ", " + std::to_string(crc(d)) + ")";
        if (!batch.empty() &&
            (insert.size() + batch.size() + 2 + row.size() > cap ||
             batch_bytes + d.size() > kTxnBytes) &&
            !flush())
            return false;
        if (!batch.empty())
            batch += ", ";
        batch += row;
        batch_bytes += d.size();
        batch_rows++;
        return true;
    }
};

/* Vector and link chunks: small ones (a target of a few nodes per chunk) share
 * a statement of about kChunkBatchBytes; a chunk larger than that goes alone,
 * as before. Their size is already within the row limit (per_chunk()). */
RowBatch chunk_batch(Writer& w, const Limits& lim, const char* table, const std::string& I,
                     const std::string& G, const std::string& version) {
    return RowBatch{w, std::string("INSERT INTO myvector.") + table + " VALUES ",
                    "(" + I + ", " + G + ", ", version,
                    std::min(lim.stmt_limit, kChunkBatchBytes)};
}

/* Upper rows: as many as the statement limit allows. A row must fit in a
 * statement by itself. */
struct UpperWriter {
    Writer& w;
    const Limits& lim;
    RowBatch rows;

    UpperWriter(Writer& w_, const Limits& lim_, const std::string& I, const std::string& G,
                const std::string& version)
        : w(w_), lim(lim_),
          rows{w_, "INSERT INTO myvector.index_upper VALUES ", "(" + I + ", " + G + ", ",
               version, lim_.stmt_limit} {}

    bool flush() { return rows.flush(); }
    bool add(size_t node, const std::string& d) {
        /* The row's text: prefix, node id, version, hex literal, CRC. */
        size_t text = rows.insert.size() + rows.row_prefix.size() + 2 * d.size() + 64;
        if (d.size() > lim.row_limit || text > lim.stmt_limit) {
            *w.e = "a node's upper-level links (" + std::to_string(d.size()) +
                   " bytes) don't fit in max_allowed_packet (" + lim.map_s + ")";
            return false;
        }
        return rows.add(node, d);
    }
};

/* Delete an index's rows, its header row included, without logging it: rows
 * stored in standalone mode exist on this server only, so a logged change to
 * them would fail on every replica (RFC-005 4.10). */
bool purge_local(Session& s, const std::string& I, std::string* e) {
    if (!s.exec("SET SESSION sql_log_bin = 0", e))
        return false;
    bool ok = true;
    for (const char* t : {"index_vectors", "index_links", "index_upper"})
        ok = ok && delete_batched(s, I, t, "index_id = " + I, e, false);
    ok = ok && s.exec("DELETE FROM myvector.index_meta WHERE index_id = " + I +
                          " AND format_version = " + std::to_string(kFormatStandalone),
                      e);
    std::string ignore;
    if (!s.exec("SET SESSION sql_log_bin = 1", ok ? e : &ignore))
        ok = false;
    return ok;
}

/* SQL LIKE as replication's wild filters use it: % and _, backslash escapes. */
bool wild_match(const char* p, const char* t) {
    for (; *p; p++, t++) {
        if (*p == '%') {
            while (*p == '%')
                p++;
            if (!*p)
                return true;
            for (; *t; t++)
                if (wild_match(p, t))
                    return true;
            return false;
        }
        if (!*t)
            return false;
        if (*p == '_')
            continue;
        if (*p == '\\' && p[1])
            p++;
        if (*p != *t)
            return false;
    }
    return !*t;
}

/* The names of a filter rule. fold: the server compares names without regard
 * to case (lower_case_table_names is not 0). Spaces inside a name stay. */
std::vector<std::string> split_list(const std::string& text, bool fold) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&] {
        const size_t a = cur.find_first_not_of(' ');
        if (a != std::string::npos)
            out.push_back(cur.substr(a, cur.find_last_not_of(' ') - a + 1));
        cur.clear();
    };
    for (char c : text) {
        if (c == ',')
            flush();
        else if (c != '`')
            cur += fold ? (char)tolower((unsigned char)c) : c;
    }
    flush();
    return out;
}

/* Which replication filter keeps changes of the myvector schema from this
 * server ("NAME = rule"), or "". filters: (FILTER_NAME, FILTER_RULE) rows. */
std::string filter_problem(const std::vector<std::pair<std::string, std::string>>& filters,
                           bool fold) {
    const char* tables[] = {"myvector.index_meta", "myvector.index_vectors",
                            "myvector.index_links", "myvector.index_upper"};
    auto has = [](const std::vector<std::string>& v, const std::string& x) {
        for (const std::string& i : v)
            if (i == x)
                return true;
        return false;
    };
    auto matches = [](const std::vector<std::string>& v, const std::string& x) {
        for (const std::string& i : v)
            if (wild_match(i.c_str(), x.c_str()))
                return true;
        return false;
    };
    /* The table "do" lists are judged together: a table one of them names
     * passes, whatever the other says. */
    std::vector<std::string> do_table, wild_do;
    std::string do_text;
    for (const auto& f : filters) {
        if (f.second.empty())
            continue;
        if (f.first == "REPLICATE_DO_TABLE" || f.first == "REPLICATE_WILD_DO_TABLE") {
            std::vector<std::string> rule = split_list(f.second, fold);
            auto& into = f.first == "REPLICATE_DO_TABLE" ? do_table : wild_do;
            into.insert(into.end(), rule.begin(), rule.end());
            do_text += (do_text.empty() ? "" : "; ") + f.first + " = " + f.second;
        }
    }
    if (!do_text.empty())
        for (const char* t : tables)
            if (!has(do_table, t) && !matches(wild_do, t))
                return do_text;
    for (const auto& f : filters) {
        const std::string& name = f.first;
        if (f.second.empty())
            continue;
        const std::vector<std::string> rule = split_list(f.second, fold);
        bool bad = false;
        if (name == "REPLICATE_DO_DB")
            bad = !has(rule, "myvector");
        else if (name == "REPLICATE_IGNORE_DB")
            bad = has(rule, "myvector");
        else if (name == "REPLICATE_REWRITE_DB")
        {
            /* "(from,to),(from,to)": a pair that names the schema on either
             * side takes its rows elsewhere, or brings others into it. */
            std::string names;
            for (char c : f.second)
                if (c != '(' && c != ')')
                    names += c;
            bad = has(split_list(names, fold), "myvector");
        }
        else
            for (const char* t : tables) {
                if (name == "REPLICATE_IGNORE_TABLE")
                    bad = bad || has(rule, t);
                else if (name == "REPLICATE_WILD_IGNORE_TABLE")
                    bad = bad || matches(rule, t);
            }
        if (bad)
            return name + " = " + f.second;
    }
    return "";
}

/* What keeps this server from following the indexes other servers write
 * (*problem), or "" (RFC-005 4.10); *warning: something to tell the operator
 * that does not. False if it could not be found out (*e). */
bool follower_requirements(Session& s, std::string* problem, std::string* warning,
                           std::string* e) {
    problem->clear();
    warning->clear();
    long long channels = 0;
    if (!channel_count(s, &channels, e))
        return false;
    if (channels == 0)
        return true;  // not a replica: nothing to follow
    std::string workers, order;
    if (!scalar(s, "SELECT @@GLOBAL.replica_parallel_workers", &workers, e) ||
        !scalar(s, "SELECT @@GLOBAL.replica_preserve_commit_order", &order, e))
        return false;
    if (!workers.empty() && std::stoll(workers) > 1 && order != "1") {
        *problem = "replica_preserve_commit_order must be ON while "
                  "replica_parallel_workers is above 1: otherwise a checkpoint "
                  "can become visible here before all of its rows";
        return true;
    }
    /* The filters each channel applies. The global ones are only
     * what a new channel starts with, and a channel's own rule of
     * a type replaces the global one, so they say nothing here.
     * Which channel brings the index rows is not known: every
     * one must let them through. */
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> filters;
    if (!s.query("SELECT CHANNEL_NAME, FILTER_NAME, FILTER_RULE FROM "
                 "performance_schema.replication_applier_filters",
                 [&](const Row& r) {
                     filters[r.cols[0]].emplace_back(r.cols[1], r.cols[2]);
                     return true;
                 },
                 e))
        return false;
    std::string lctn;
    if (!scalar(s, "SELECT @@GLOBAL.lower_case_table_names", &lctn, e))
        return false;
    for (const auto& ch : filters) {
        std::string f = filter_problem(ch.second, lctn != "0");
        if (f.empty())
            continue;
        *problem = "a replication filter (" + f + ") of channel '" + ch.first +
                  "' keeps changes of the myvector schema from this server: "
                  "the index rows would never arrive";
        return true;
    }
    std::string local;
    if (scalar(s,
               "SELECT COUNT(*) FROM myvector.index_meta WHERE format_version = " +
                   std::to_string(kFormatStandalone),
               &local, e) &&
        !local.empty() && local != "0")
        *warning = local + " row(s) of myvector.index_meta are from standalone "
                   "mode. Drop those indexes on this server "
                   "(MYVECTOR_INDEX_DROP, with read_only and super_read_only "
                   "off for the call) before the primary builds them, or "
                   "replication stops here on a duplicate key";
    return true;
}

/* Delete the versions before `version` of the rows named by ids. */
bool delete_older(Session& s, const char* table, const char* id_col, const std::string& I,
                  const std::string& G, const std::string& version,
                  const std::vector<size_t>& ids, std::string* e) {
    const size_t per = 500;
    for (size_t a = 0; a < ids.size(); a += per) {
        std::string in;
        for (size_t i = a; i < std::min(ids.size(), a + per); i++)
            in += (in.empty() ? "" : ",") + std::to_string(ids[i]);
        if (!write_one(s, I,
                       std::string("DELETE FROM myvector.") + table + " WHERE index_id = " +
                           I + " AND generation = " + G + " AND " + id_col + " IN (" + in +
                           ") AND version < " + version,
                       nullptr, e))
            return false;
    }
    return true;
}

class InnoDbIndexStore : public IndexStore {
public:
    std::string checkServer() override {
        std::string problem, err;
        bool ok = run(
            [&](Session& s, std::string* e) {
                problem = server_problem(s, false);
                (void)e;
                return true;
            },
            &err);
        return ok ? problem : err;
    }

    bool save(const std::string& name, const GraphSource& src, Position* at,
              std::string* err, bool from_file) override {
        return run(
            [&](Session& s, std::string* e) {
                return save_in(s, name, src, at, e, from_file);
            },
            err);
    }

    bool info(const std::string& name, Info* out, std::string* err) override {
        *out = Info();
        bool no_table = false;
        bool ok = run(
            [&](Session& s, std::string* e) {
                std::string state, gen, stored_name;
                /* Bounded, as session_setup() does (which needs the schema):
                 * the default metadata lock wait is a year, and this thread
                 * serves every index. */
                if (!s.exec("SET SESSION lock_wait_timeout = 120", e) ||
                    !s.exec("SET SESSION innodb_lock_wait_timeout = 120", e))
                    return false;
                std::string format, writer, at;
                bool never = false;
                if (!s.query("SELECT state, generation, HEX(index_name), format_version, "
                             "writer_uuid = @@server_uuid, "
                             "TIMESTAMPDIFF(SECOND, '1970-01-01 00:00:00', ckpt_time), "
                             "ckpt_seq = 0 "
                             "FROM myvector.index_meta WHERE " +
                                 by_name(name),
                             [&](const Row& r) {
                                 state = r.cols[0];
                                 gen = r.cols[1];
                                 stored_name = r.cols[2];
                                 format = r.cols[3];
                                 writer = r.cols[4];
                                 at = r.cols[5];
                                 never = r.cols[6] == "1";
                                 return false;
                             },
                             e)) {
                    /* A server where the install script's schema was never
                     * created has no index stored in it. */
                    no_table = e->compare(0, 11, "error 1146:") == 0 ||  // no such table
                               e->compare(0, 11, "error 1049:") == 0;    // no such schema
                    return false;
                }
                if (state.empty() || stored_name != hex(name.data(), name.size()))
                    return true;
                out->generation = std::stoull(gen);
                out->format = format.empty() ? 0 : std::stoi(format);
                out->writer = writer == "1";
                out->time_epoch = at.empty() ? 0 : std::atoll(at.c_str());
                out->never_active = never && state == "dropped";
                out->state = state == "active"                ? RowState::Active
                             : state == "dropped"             ? RowState::Dropped
                             : state == "migrating_from_file" ? RowState::MigratingFromFile
                                                              : RowState::MigratingToFile;
                return true;
            },
            err);
        /* No schema: nothing is stored on this server. The same if no
         * storage session has ever opened here, which is what a server looks
         * like where the install script was not run since storage=innodb
         * exists (the connect error carries no code to tell that apart).
         * Once one has opened, a failure to open another is an error: the
         * caller must not take it for "no stored copy". */
        if (!ok && (no_table ||
                    (!g_session_opened && err != nullptr &&
                     err->compare(0, 31, "could not open a storage sessio") == 0))) {
            *out = Info();
            return true;
        }
        return ok;
    }

    bool activate(const std::string& name, unsigned long long generation,
                  std::string* err) override {
        return run(
            [&](Session& s, std::string* e) {
                if (!session_setup(s, e))
                    return false;
                const std::string where = " WHERE " + by_name(name) + " AND generation = " +
                                          std::to_string(generation);
                if (!s.exec("UPDATE myvector.index_meta SET state = 'active'" + where +
                                " AND state = 'migrating_from_file'" +
                                /* Replicated mode: never a row from standalone
                                 * mode, which the replicas do not have. */
                                (g_replicated ? " AND writer_uuid = @@server_uuid AND "
                                                "format_version = " +
                                                    std::to_string(kFormatReplicated)
                                              : std::string()),
                            e))
                    return false;
                if (s.affected_rows() == 1)
                    return true;
                std::string state;
                if (!scalar(s, "SELECT state FROM myvector.index_meta" + where, &state, e))
                    return false;
                if (state == "active")
                    return true;
                *e = "the stored index changed during the migration";
                return false;
            },
            err);
    }

    bool checkpoint(const std::string& name, const GraphSource& src, const Delta& delta,
                    bool cleanup, Position* at, std::string* err) override {
        return run(
            [&](Session& s, std::string* e) {
                return checkpoint_in(s, name, src, delta, cleanup, at, e);
            },
            err);
    }

    LoadStatus load(const std::string& name, const std::string& metric, int dim,
                    const GraphSink& sink, Position* at, std::string* gtids,
                    std::string* err) override {
        LoadStatus status = LoadStatus::Unavailable;  // if no session opens
        run(
            [&](Session& s, std::string* e) {
                status = LoadStatus::Failed;  // if load_in throws on stored data
                status = load_in(s, name, metric, dim, sink, at, gtids, e);
                s.exec("COMMIT", nullptr);
                /* Standalone mode (RFC-005 4.8): the server that loads an
                 * index is its writer from then on. Rows that came with a
                 * copied datadir or a restore name another server, and a
                 * checkpoint would refuse them. In replicated mode the role
                 * is what the row says (4.10): a load never changes it. */
                std::string we;
                if (status == LoadStatus::Ok && !g_replicated &&
                    !s.exec("UPDATE myvector.index_meta SET writer_uuid = @@server_uuid "
                            "WHERE " + by_name(name) + " AND generation = " +
                                std::to_string(at->generation) +
                                " AND writer_uuid <> @@server_uuid",
                            &we))
                    MYVEC_LOG_WARN("Index %s: could not take over the stored index as its "
                                   "writer (%s); checkpoints will fail until it is rebuilt.",
                                   name.c_str(), we.c_str());
                return status == LoadStatus::Ok || status == LoadStatus::NotSaved;
            },
            err);
        return status;
    }

    bool drop(const std::string& name, std::string* err) override {
        return run(
            [&](Session& s, std::string* e) {
                if (!session_setup(s, e))
                    return false;
                MetaRow m;
                if (!read_meta(s, name, false, &m, e))
                    return false;
                if (!m.found || !m.name_matches)
                    return true;  // nothing stored under this exact name
                std::string problem;
                if (!mode_problem(s, m, Write::Drop, &problem, e))
                    return false;
                if (!problem.empty()) {
                    *e = problem;
                    return false;
                }
                const std::string& id = m.id;
                /* Rows from standalone mode on a server now in replicated
                 * mode: no other server has them, and the next build inserts
                 * a new header row that every server gets. */
                if (g_replicated && m.format == kFormatStandalone)
                    return purge_local(s, id, e);
                /* A logged drop: checked here as well, since a table dropped
                 * under the index gets here without the procedure's check. */
                if (g_replicated) {
                    problem = server_problem(s, true);
                    if (!problem.empty()) {
                        *e = problem;
                        return false;
                    }
                }
                /* Standalone mode: this server is the writer of what it
                 * drops, whatever a copied datadir says. */
                if (!g_replicated &&
                    !s.exec("UPDATE myvector.index_meta SET writer_uuid = @@server_uuid "
                            "WHERE index_id = " + id + " AND writer_uuid <> @@server_uuid",
                            e))
                    return false;
                // Tombstone first: the index is gone at once and keeps its
                // generation counter (RFC-005 4.11).
                // A copy that never became the index (a move to InnoDB taken
                // back) says so with checkpoint 0: Info::never_active.
                // (ckpt_seq first: an UPDATE assigns left to right.)
                if (!s.exec("UPDATE myvector.index_meta SET ckpt_seq = IF(state = "
                            "'migrating_from_file', 0, ckpt_seq), state = 'dropped' "
                            "WHERE index_id = " + id + " AND writer_uuid = @@server_uuid",
                            e))
                    return false;
                for (const char* t : {"index_vectors", "index_links", "index_upper"})
                    if (!delete_batched(s, id, t, "index_id = " + id, e))
                        return false;
                return true;
            },
            err);
    }

    bool beginToFile(const std::string& name, unsigned long long generation,
                     std::string* err) override {
        return run(
            [&](Session& s, std::string* e) {
                if (!session_setup(s, e))
                    return false;
                const std::string where = " WHERE " + by_name(name) + " AND generation = " +
                                          std::to_string(generation);
                /* UTC: the server that ends the period may be another one,
                 * in another time zone. */
                if (!s.exec("UPDATE myvector.index_meta SET state = 'migrating_to_file', "
                            "ckpt_time = UTC_TIMESTAMP(6)" + where +
                                " AND state = 'active' AND writer_uuid = @@server_uuid AND "
                                "format_version = " + std::to_string(kFormatReplicated),
                            e))
                    return false;
                if (s.affected_rows() == 1)
                    return true;
                std::string state;
                if (!scalar(s, "SELECT state FROM myvector.index_meta" + where, &state, e))
                    return false;
                if (state == "migrating_to_file")
                    return true;
                *e = "the stored index changed during the migration";
                return false;
            },
            err);
    }

    bool expireToFile(
        long long retain_seconds,
        const std::function<bool(const std::string&, unsigned long long, bool)>& removable,
        std::vector<std::string>* names, std::vector<std::string>* held,
        std::string* err) override {
        names->clear();
        held->clear();
        if (retain_seconds < 0)
            retain_seconds = 0;
        return run(
            [&](Session& s, std::string* e) {
                /* Short waits: this runs on the thread every index's storage
                 * uses, every few seconds. */
                const char* brief = "SET SESSION lock_wait_timeout = 5, "
                                    "innodb_lock_wait_timeout = 5";
                if (!s.exec(brief, e))
                    return false;
                struct Due {
                    std::string id, name;
                    unsigned long long generation = 0;
                    bool twice = false;
                };
                std::vector<Due> due;
                const std::string R = std::to_string(retain_seconds);
                /* ckpt_time is UTC here (beginToFile()), whatever the time
                 * zone of this server or of the one that wrote it. */
                if (!s.query("SELECT index_id, HEX(index_name), generation, ckpt_time <= "
                             "UTC_TIMESTAMP(6) - INTERVAL 2 * " + R + " SECOND "
                             "FROM myvector.index_meta "
                             "WHERE state = 'migrating_to_file' AND format_version = " +
                                 std::to_string(kFormatReplicated) +
                                 " AND writer_uuid = @@server_uuid AND ckpt_time <= "
                                 "UTC_TIMESTAMP(6) - INTERVAL " + R + " SECOND",
                             [&](const Row& r) {
                                 Due d;
                                 d.id = r.cols[0];
                                 d.generation = std::stoull(r.cols[2]);
                                 d.twice = r.cols[3] == "1";
                                 if (unhex(r.cols[1], &d.name))
                                     due.push_back(d);
                                 return true;
                             },
                             e))
                    return false;
                if (due.empty())
                    return true;
                /* (session_setup() sets the long waits of a save.) */
                if (!session_setup(s, e) || !s.exec(brief, e))
                    return false;
                /* Not writable now (read_only, say): the rows wait. */
                if (!server_problem(s, true).empty())
                    return true;
                for (const Due& d : due) {
                    if (!removable(d.name, d.generation, d.twice)) {
                        held->push_back(d.name);
                        continue;
                    }
                    // Tombstone first, as drop(): the copy is gone at once.
                    if (!s.exec("UPDATE myvector.index_meta SET state = 'dropped' WHERE "
                                "index_id = " + d.id + " AND state = 'migrating_to_file' "
                                "AND writer_uuid = @@server_uuid",
                                e))
                        return false;
                    if (s.affected_rows() != 1)
                        continue;  // taken over, dropped or moved back meanwhile
                    names->push_back(d.name);
                    for (const char* t : {"index_vectors", "index_links", "index_upper"})
                        if (!delete_batched(s, d.id, t, "index_id = " + d.id, e)) {
                            /* The row is a tombstone; a load of the index on
                             * this server deletes what is left. */
                            *e = "index " + d.name + ": its row is dropped, but not all "
                                 "of its chunks were deleted (" + *e + "); "
                                 "MYVECTOR_INDEX_LOAD of it on this server deletes them";
                            return false;
                        }
                }
                return true;
            },
            err);
    }

    bool exists(const std::string& name) override {
        std::string state, err;
        bool ok = run(
            [&](Session& s, std::string* e) {
                return scalar(s, "SELECT state FROM myvector.index_meta WHERE " + by_name(name),
                              &state, e);
            },
            &err);
        return !ok || state == "active";
    }

    bool replicated() const override { return g_replicated; }

    std::string writeProblem(const std::string& name, Write what) override {
        std::string problem, err;
        bool ok = run(
            [&](Session& s, std::string* e) {
                if (!s.exec("SET SESSION lock_wait_timeout = 120", e) ||
                    !s.exec("SET SESSION innodb_lock_wait_timeout = 120", e))
                    return false;
                MetaRow m;
                if (!read_meta(s, name, false, &m, e))
                    return false;
                if (m.found && !m.name_matches)
                    return true;
                if (!mode_problem(s, m, what, &problem, e)) {
                    problem = *e;
                    return true;
                }
                /* A drop of rows from standalone mode is not logged. */
                const bool logged = !(what == Write::Drop &&
                                      (!m.found || m.format == kFormatStandalone));
                if (problem.empty() && g_replicated)
                    problem = server_problem(s, true, logged);
                return true;
            },
            &err);
        /* Not found out is not allowed: the caller would give up the index
         * it serves for a write that is then refused. */
        if (!ok && problem.empty())
            problem = "whether this server may write its stored index could not be "
                      "checked (" + err + ")";
        return problem;
    }

    bool followState(std::vector<Followed>* out, std::string* err) override {
        out->clear();
        return run(
            [&](Session& s, std::string* e) {
                /* Short: this runs every second on the thread every index's
                 * storage uses. */
                if (!s.exec("SET SESSION lock_wait_timeout = 5", e))
                    return false;
                return s.query(
                    "SELECT HEX(index_name), state, format_version, generation, ckpt_seq, "
                    "writer_uuid = @@server_uuid, writer_uuid, "
                    "TIMESTAMPDIFF(SECOND, '1970-01-01 00:00:00', ckpt_time) "
                    "FROM myvector.index_meta",
                    [&](const Row& r) {
                        Followed f;
                        if (!unhex(r.cols[0], &f.name))
                            return true;
                        f.state = r.cols[1] == "active"                ? RowState::Active
                                  : r.cols[1] == "dropped"             ? RowState::Dropped
                                  : r.cols[1] == "migrating_from_file" ? RowState::MigratingFromFile
                                                                       : RowState::MigratingToFile;
                        f.format = std::stoi(r.cols[2]);
                        f.generation = std::stoull(r.cols[3]);
                        f.ckpt_seq = std::stoull(r.cols[4]);
                        f.writer = r.cols[5] == "1";
                        f.writer_uuid = r.cols[6];
                        f.time_epoch = std::atoll(r.cols[7].c_str());
                        out->push_back(f);
                        return true;
                    },
                    e);
            },
            err);
    }

    DeltaStatus loadDelta(const std::string& name, const Position& from, size_t max_bytes,
                          const Delta& local, StoredDelta* out, std::string* err) override {
        DeltaStatus status = DeltaStatus::Unavailable;
        run(
            [&](Session& s, std::string* e) {
                status = DeltaStatus::Failed;  // if delta_in throws on stored data
                status = delta_in(s, name, from, max_bytes, local, out, e);
                s.exec("COMMIT", nullptr);
                return status == DeltaStatus::Ok || status == DeltaStatus::Unchanged;
            },
            err);
        return status;
    }

    bool takeover(std::string* problem, unsigned long long* claimed, bool* replays_logged,
                  std::string* err) override {
        problem->clear();
        *claimed = 0;
        *replays_logged = false;
        return run(
            [&](Session& s, std::string* e) {
                if (!g_replicated) {
                    *problem = "myvector_index_replication is OFF on this server: there "
                               "is nothing to take over";
                    return true;
                }
                if (!session_setup(s, e))
                    return false;
                *problem = server_problem(s, true);
                if (!problem->empty())
                    return true;
                long long channels = 0;
                if (!channel_count(s, &channels, e))
                    return false;
                if (channels > 0) {
                    /* After a takeover nothing from the old primary may
                     * arrive here. (SIGNAL carries 128 characters.) */
                    *problem = "a replication channel is configured here: run STOP REPLICA "
                               "and RESET REPLICA ALL first";
                    return true;
                }
                std::string lru;
                if (!scalar(s, "SELECT @@GLOBAL.log_replica_updates", &lru, e))
                    return false;
                *replays_logged = lru == "1";
                /* Every row of replicated mode, tombstones too (their names
                 * are built again here). One statement, one transaction:
                 * this server's replicas, and the old writer if it comes
                 * back as one, get all of it or none. */
                if (!s.exec("UPDATE myvector.index_meta SET writer_uuid = @@server_uuid "
                            "WHERE format_version = " + std::to_string(kFormatReplicated) +
                                " AND writer_uuid <> @@server_uuid",
                            e))
                    return false;
                *claimed = s.affected_rows();
                return true;
            },
            err);
    }

    bool replicasConnected(const std::vector<unsigned long>& own, long long* n,
                           std::string* err) override {
        *n = 0;
        return run(
            [&](Session& s, std::string* e) {
                /* threads, not processlist: it shows other accounts' sessions
                 * without the PROCESS privilege. */
                std::string sql = "SELECT COUNT(*) FROM performance_schema.threads WHERE "
                                  "PROCESSLIST_COMMAND LIKE 'Binlog Dump%'";
                if (!own.empty()) {
                    sql += " AND PROCESSLIST_ID NOT IN (";
                    for (size_t i = 0; i < own.size(); i++)
                        sql += (i ? "," : "") + std::to_string(own[i]);
                    sql += ")";
                }
                std::string v;
                if (!scalar(s, sql, &v, e))
                    return false;
                *n = v.empty() ? 0 : std::stoll(v);
                return true;
            },
            err);
    }

    bool followerProblem(std::string* problem_out, std::string* warning,
                         std::string* err_out) override {
        std::string problem, err;
        bool ok = run(
            [&](Session& s, std::string* e) {
                /* Short: this runs on the thread every index's storage uses. */
                if (!s.exec("SET SESSION lock_wait_timeout = 5", e))
                    return false;
                return follower_requirements(s, &problem, warning, e);
            },
            &err);
        *problem_out = problem;
        *err_out = err;
        return ok;
    }

private:
    /* The follower's read of RFC-005 4.10, steps 1 to 4. */
    static DeltaStatus delta_in(Session& s, const std::string& name, const Position& from,
                                size_t max_bytes, const Delta& local, StoredDelta* out,
                                std::string* e) {
        *out = StoredDelta();
        if (!session_setup(s, e) ||
            !s.exec("START TRANSACTION WITH CONSISTENT SNAPSHOT", e))
            return DeltaStatus::Unavailable;
        Row meta;
        bool found = false;
        if (!s.query("SELECT index_id, state, format_version, generation, ckpt_seq, "
                     "HEX(header), header_crc32, vec_chunk_nodes, lnk_chunk_nodes, "
                     "node_count, HEX(index_name), update_ts, ckpt_chunks, ckpt_gtids "
                     "FROM myvector.index_meta WHERE " + by_name(name),
                     [&](const Row& r) {
                         found = true;
                         meta = r;
                         return false;
                     },
                     e))
            return DeltaStatus::Unavailable;
        if (!found || !readable_state(meta.cols[1]) ||
            meta.cols[10] != hex(name.data(), name.size()) ||
            std::stoi(meta.cols[2]) != own_format() ||
            std::stoull(meta.cols[3]) != from.generation ||
            std::stoull(meta.cols[4]) < from.ckpt_seq)
            return DeltaStatus::Reload;
        if (std::stoull(meta.cols[4]) == from.ckpt_seq)
            return DeltaStatus::Unchanged;
        const std::string I = meta.cols[0], G = meta.cols[3], SEQ = meta.cols[4];
        const std::string FROM = std::to_string(from.ckpt_seq);
        if (!unhex(meta.cols[5], &out->header) ||
            crc(out->header) != std::stoul(meta.cols[6])) {
            *e = "stored index header fails its CRC check";
            return DeltaStatus::Failed;
        }
        const size_t vec_nodes = std::stoull(meta.cols[7]);
        const size_t lnk_nodes = std::stoull(meta.cols[8]);
        if (vec_nodes == 0 || lnk_nodes == 0 ||
            (from.vec_chunk_nodes != 0 && from.vec_chunk_nodes != vec_nodes) ||
            (from.lnk_chunk_nodes != 0 && from.lnk_chunk_nodes != lnk_nodes))
            return DeltaStatus::Reload;
        out->node_count = std::stoull(meta.cols[9]);
        out->update_ts = std::stoull(meta.cols[11]);
        out->gtids = meta.cols[13];

        struct Tab {
            const char* table;
            const char* key;
            const char* col;
            size_t per;  // nodes per row; 1 for upper rows
            std::vector<std::pair<size_t, std::string>>* into;
        };
        const Tab tabs[] = {{"index_vectors", "chunk_id", "data", vec_nodes, &out->vectors},
                            {"index_links", "chunk_id", "level0", lnk_nodes, &out->links},
                            {"index_upper", "node_id", "links", 1, &out->upper}};
        /* Step 3: the last checkpoint's rows must all be here. The applier
         * commits in the writer's order (followerProblem()), so the earlier
         * checkpoints' rows then are too. */
        unsigned long long have = 0;
        for (const Tab& t : tabs) {
            std::string c;
            if (!scalar(s, std::string("SELECT COUNT(*) FROM myvector.") + t.table +
                               " WHERE index_id = " + I + " AND generation = " + G +
                               " AND version = " + SEQ,
                        &c, e))
                return DeltaStatus::Unavailable;
            have += std::stoull(c);
        }
        const unsigned long long want = std::stoull(meta.cols[12]);
        if (have < want) {
            *e = std::to_string(have) + " of the " + std::to_string(want) +
                 " rows of checkpoint " + SEQ + " have arrived";
            return DeltaStatus::NotReady;
        }
        /* How much it is, before reading it. */
        const std::string range = " WHERE index_id = " + I + " AND generation = " + G +
                                  " AND version > " + FROM + " AND version <= " + SEQ;
        size_t largest[3] = {0, 0, 0};
        for (size_t i = 0; i < 3; i++) {
            const Tab& t = tabs[i];
            bool ok = s.query(std::string("SELECT COALESCE(SUM(LENGTH(") + t.col +
                                  ")), 0), COALESCE(MAX(LENGTH(" + t.col +
                                  ")), 0) FROM myvector." + t.table + range,
                              [&](const Row& r) {
                                  out->bytes += std::stoull(r.cols[0]);
                                  largest[i] = std::stoull(r.cols[1]);
                                  return false;
                              },
                              e);
            if (!ok)
                return DeltaStatus::Unavailable;
        }
        if (out->bytes > max_bytes) {
            *e = std::to_string(out->bytes) + " bytes changed";
            return DeltaStatus::TooLarge;
        }
        /* Step 4: the newest version in the range of every row that has one,
         * a page of about kLoadBatchBytes at a time (HEX doubles it). */
        for (size_t i = 0; i < 3; i++) {
            const Tab& t = tabs[i];
            const size_t page =
                std::max<size_t>(1, kLoadBatchBytes / (2 * std::max<size_t>(1, largest[i])));
            long long last = -1;
            std::string fail;
            for (;;) {
                size_t rows = 0;
                bool ok = s.query(
                    std::string("SELECT ") + t.key + ", crc32, HEX(" + t.col +
                        ") FROM myvector." + t.table + range + " AND " + t.key + " > " +
                        std::to_string(last) + " ORDER BY " + t.key + ", version DESC LIMIT " +
                        std::to_string(page),
                    [&](const Row& r) {
                        rows++;
                        long long k = std::stoll(r.cols[0]);
                        if (k == last)
                            return true;  // an older version of the row just read
                        std::string d;
                        if (!unhex(r.cols[2], &d) || crc(d) != std::stoul(r.cols[1])) {
                            fail = std::string(t.table) + ": row " + r.cols[0] +
                                   " fails its CRC check";
                            return false;
                        }
                        t.into->emplace_back((size_t)k * t.per, std::move(d));
                        last = k;
                        return true;
                    },
                    e);
                if (!ok)
                    return DeltaStatus::Unavailable;
                if (!fail.empty()) {
                    *e = fail;
                    return DeltaStatus::Failed;
                }
                if (rows < page)
                    break;
            }
        }
        /* Catch-up (4.10): the rows holding nodes the follower changed in
         * memory, unless the checkpoints changed them too and they were read
         * above. Their newest version up to the checkpoint is the writer's
         * state of them. Nodes past the checkpoint's count are the
         * follower's own and have no row. */
        const std::vector<size_t>* changed_here[3] = {&local.vector_nodes, &local.link_nodes,
                                                      &local.upper_nodes};
        for (size_t i = 0; i < 3; i++) {
            const Tab& t = tabs[i];
            std::set<size_t> have, want;
            for (const auto& r : *t.into)
                have.insert(r.first / t.per);
            for (size_t node : *changed_here[i])
                if (node < out->node_count && !have.count(node / t.per))
                    want.insert(node / t.per);
            if (want.empty())
                continue;
            /* How large one row is, for the page size: chunks of a
             * generation are all of one size but the last. */
            size_t row_bytes = largest[i];
            std::string len;
            if (!scalar(s, std::string("SELECT COALESCE(MAX(LENGTH(") + t.col +
                               ")), 0) FROM myvector." + t.table + " WHERE index_id = " + I +
                               " AND generation = " + G + " AND version <= " + SEQ + " AND " +
                               t.key + " = " + std::to_string(*want.begin()),
                        &len, e))
                return DeltaStatus::Unavailable;
            row_bytes = std::max<size_t>(row_bytes, len.empty() ? 0 : std::stoull(len));
            const size_t page = std::min<size_t>(
                500, std::max<size_t>(1, kLoadBatchBytes / (2 * std::max<size_t>(1, row_bytes))));
            std::string fail;
            for (auto it = want.begin(); it != want.end();) {
                std::string ids;
                for (size_t n = 0; n < page && it != want.end(); n++, ++it)
                    ids += (ids.empty() ? "" : ",") + std::to_string(*it);
                long long last = -1;
                bool ok = s.query(
                    std::string("SELECT ") + t.key + ", crc32, HEX(" + t.col +
                        ") FROM myvector." + t.table + " WHERE index_id = " + I +
                        " AND generation = " + G + " AND version <= " + SEQ + " AND " + t.key +
                        " IN (" + ids + ") ORDER BY " + t.key + ", version DESC",
                    [&](const Row& r) {
                        long long k = std::stoll(r.cols[0]);
                        if (k == last)
                            return true;  // an older version of the row just read
                        std::string d;
                        if (!unhex(r.cols[2], &d) || crc(d) != std::stoul(r.cols[1])) {
                            fail = std::string(t.table) + ": row " + r.cols[0] +
                                   " fails its CRC check";
                            return false;
                        }
                        out->bytes += d.size();
                        t.into->emplace_back((size_t)k * t.per, std::move(d));
                        have.insert((size_t)k);
                        last = k;
                        return true;
                    },
                    e);
                if (!ok)
                    return DeltaStatus::Unavailable;
                if (!fail.empty()) {
                    *e = fail;
                    return DeltaStatus::Failed;
                }
                if (out->bytes > max_bytes) {
                    *e = std::to_string(out->bytes) + " bytes changed, with what was "
                         "changed in memory here";
                    return DeltaStatus::TooLarge;
                }
            }
            for (size_t k : want)
                if (!have.count(k)) {
                    *e = std::string(t.table) + ": row " + std::to_string(k) +
                         ", changed in memory here, is not stored";
                    return DeltaStatus::Reload;
                }
            std::sort(t.into->begin(), t.into->end(),
                      [](const std::pair<size_t, std::string>& a,
                         const std::pair<size_t, std::string>& b) { return a.first < b.first; });
        }
        out->at = from;
        out->at.ckpt_seq = std::stoull(SEQ);
        out->at.vec_chunk_nodes = vec_nodes;
        out->at.lnk_chunk_nodes = lnk_nodes;
        out->at.vector_chunks = out->vectors.size();
        out->at.link_chunks = out->links.size();
        out->at.upper_rows = out->upper.size();
        out->at.bytes = out->bytes;
        return DeltaStatus::Ok;
    }

    /* Two saves of one index never overlap: every store job runs on the single
     * storage thread, one at a time, so generation allocation, cleanup of
     * leftovers and publication can't interleave with another build's. */
    static bool save_in(Session& s, const std::string& name, const GraphSource& src,
                        Position* at, std::string* e, bool from_file) {
        if (!session_setup(s, e))
            return false;
        std::string problem = server_problem(s, true);
        if (!problem.empty()) {
            *e = problem;
            return false;
        }

        // Chunk sizes: the RFC defaults, clamped to what one row may hold.
        Limits lim;
        if (!read_limits(s, &lim, e))
            return false;
        /* The targets are targets: a record larger than one (a vector of
         * dimension 1536 against a 4 KB target) still gets a chunk of its own,
         * as long as it fits in a row at all. */
        auto per_chunk = [&](size_t target, size_t record) -> size_t {
            if (record == 0 || record > lim.row_limit)
                return 0;
            return std::max<size_t>(1, std::min(target, lim.row_limit) / record);
        };
        size_t vec_nodes = per_chunk(g_vec_chunk_target.load(), src.vector_record);
        size_t lnk_nodes = per_chunk(g_lnk_chunk_target.load(), src.link_record);
        if (vec_nodes == 0 || lnk_nodes == 0) {
            *e = "max_allowed_packet (" + lim.map_s +
                 ") is too small to store one node of this index; raise it to at least " +
                 std::to_string(2 * std::max(src.vector_record, src.link_record) +
                                kStatementOverhead);
            return false;
        }

        // 1. Find or create the index_meta row; a new one starts as a
        //    tombstone with generation 0 (RFC-005 4.6). Standalone mode: this
        //    server is the writer, so take writer_uuid (a copied datadir or a
        //    restore has another server's). Replicated mode (4.10): only the
        //    row's writer saves; a replica creates no row; and a row stored in
        //    standalone mode, which no other server has, is deleted without
        //    logging it and made anew, so that the replicas get the row. The
        //    new row carries the generation counter on.
        std::string id, gen = "0";
        if (!s.exec("START TRANSACTION", e))
            return false;
        MetaRow m;
        if (!read_meta(s, name, true, &m, e))
            return false;
        if (m.found && !m.name_matches) {
            *e = "another index already uses this name's hash slot";
            s.exec("ROLLBACK", nullptr);
            return false;
        }
        if (!mode_problem(s, m, Write::Save, &problem, e)) {
            s.exec("ROLLBACK", nullptr);
            return false;
        }
        if (!problem.empty()) {
            *e = problem;
            s.exec("ROLLBACK", nullptr);
            return false;
        }
        bool found = m.found;
        if (found) {
            id = m.id;
            gen = m.generation;
        }
        if (found && g_replicated && m.format == kFormatStandalone) {
            if (from_file) {
                *e = "it has rows from standalone mode; drop it with MYVECTOR_INDEX_DROP first";
                s.exec("ROLLBACK", nullptr);
                return false;
            }
            if (!s.exec("ROLLBACK", e) || !purge_local(s, id, e) ||
                !s.exec("START TRANSACTION", e))
                return false;
            found = false;
        }
        if (!found) {
            if (!s.exec("INSERT INTO myvector.index_meta (index_name, name_sha256, state, "
                        "format_version, generation, ckpt_seq, ckpt_chunks, header, "
                        "header_crc32, metric, dim, vec_chunk_nodes, lnk_chunk_nodes, "
                        "ckpt_gtids, writer_uuid, ckpt_time, node_count, update_ts) VALUES (" +
                            lit(name) + ", UNHEX(SHA2(" + lit(name) + ", 256)), 'dropped', " +
                            std::to_string(own_format()) + ", " + gen +
                            ", 0, 0, '', 0, '', 0, 0, 0, '', @@server_uuid, NOW(6), 0, 0)",
                        e) ||
                !scalar(s, "SELECT LAST_INSERT_ID()", &id, e))
                return false;
        } else if (!g_replicated &&
                   !s.exec("UPDATE myvector.index_meta SET writer_uuid = @@server_uuid "
                           "WHERE index_id = " + id,
                           e)) {
            return false;
        }
        if (!s.exec("COMMIT", e))
            return false;
        unsigned long long old_gen = std::stoull(gen), g = old_gen + 1;
        const std::string G = std::to_string(g), I = id;

        // 2. Rows left by an earlier build that stopped before publishing.
        for (const char* t : {"index_vectors", "index_links", "index_upper"})
            if (!delete_batched(s, I, t, "index_id = " + I + " AND generation >= " + G, e))
                return false;

        // 3. Write every chunk and upper row as version 1 of generation g, in
        //    bounded transactions.
        Writer w{s, e, I};
        const size_t n = src.node_count;
        RowBatch vec = chunk_batch(w, lim, "index_vectors", I, G, "1");
        for (size_t k = 0, first = 0; first < n; k++, first += vec_nodes)
            if (!vec.add(k, src.vectors(first, std::min(vec_nodes, n - first))))
                return false;
        if (!vec.flush())
            return false;
        RowBatch lnk = chunk_batch(w, lim, "index_links", I, G, "1");
        for (size_t k = 0, first = 0; first < n; k++, first += lnk_nodes)
            if (!lnk.add(k, src.links(first, std::min(lnk_nodes, n - first))))
                return false;
        if (!lnk.flush())
            return false;
        UpperWriter up{w, lim, I, G, "1"};
        size_t upper_rows = 0;
        for (size_t node = 0; node < n; node++) {
            std::string d = src.upper(node);
            if (d.empty())
                continue;
            if (!up.add(node, d))
                return false;
            upper_rows++;
        }
        if (!up.flush() || !w.commit())
            return false;

        // 4. Publish with a compare-and-set: exactly one row must change.
        if (!s.exec("UPDATE myvector.index_meta SET generation = " + G +
                        ", ckpt_seq = 1, ckpt_chunks = " + std::to_string(w.rows) +
                        ", state = '" + (from_file ? "migrating_from_file" : "active") +
                        "', format_version = " +
                        std::to_string(own_format()) + ", header = " + lit(src.header) +
                        ", header_crc32 = " + std::to_string(crc(src.header)) +
                        ", metric = CONVERT(" + lit(src.metric) + " USING utf8mb4), dim = " +
                        std::to_string(src.dim) +
                        ", vec_chunk_nodes = " + std::to_string(vec_nodes) +
                        ", lnk_chunk_nodes = " + std::to_string(lnk_nodes) +
                        ", ckpt_gtids = CONVERT(" + lit(src.gtids) +
                        " USING utf8mb4), ckpt_time = NOW(6), node_count = " +
                        std::to_string(n) + ", update_ts = " + std::to_string(src.update_ts) +
                        " WHERE index_id = " + I +
                        " AND generation = " + std::to_string(old_gen) +
                        " AND writer_uuid = @@server_uuid",
                    e))
            return false;
        if (s.affected_rows() != 1) {
            *e = "the index changed while it was being saved; try again";
            return false;
        }

        at->generation = g;
        at->ckpt_seq = 1;
        at->vec_chunk_nodes = vec_nodes;
        at->lnk_chunk_nodes = lnk_nodes;
        at->vector_chunks = n == 0 ? 0 : (n + vec_nodes - 1) / vec_nodes;
        at->link_chunks = n == 0 ? 0 : (n + lnk_nodes - 1) / lnk_nodes;
        at->upper_rows = upper_rows;
        at->bytes = w.bytes;

        // 5. The previous generation. The new one is published: a failure here
        //    leaves rows the next save deletes, not a failed save.
        for (const char* t : {"index_vectors", "index_links", "index_upper"}) {
            std::string de;
            if (!delete_batched(s, I, t, "index_id = " + I + " AND generation < " + G, &de)) {
                MYVEC_LOG_WARN("Index %s: rows of older generations were not deleted (%s);"
                               " the next build removes them.",
                               name.c_str(), de.c_str());
                break;
            }
        }
        return true;
    }

    /* The checkpoint of RFC-005 4.4: new versions of the rows that changed,
     * then one compare-and-set on the header row that makes them visible. A
     * crash before that leaves rows no load reads (version > ckpt_seq), which
     * the next checkpoint deletes first. */
    static bool checkpoint_in(Session& s, const std::string& name, const GraphSource& src,
                              const Delta& delta, bool cleanup, Position* at,
                              std::string* e) {
        if (!session_setup(s, e))
            return false;
        std::string problem = server_problem(s, true);
        if (!problem.empty()) {
            *e = problem;
            return false;
        }
        Limits lim;
        if (!read_limits(s, &lim, e))
            return false;

        Row meta;
        bool found = false;
        if (!s.query("SELECT index_id, state, generation, ckpt_seq, vec_chunk_nodes, "
                     "lnk_chunk_nodes, HEX(index_name), writer_uuid = @@server_uuid, "
                     "format_version FROM myvector.index_meta WHERE " + by_name(name),
                     [&](const Row& r) {
                         found = true;
                         meta = r;
                         return false;
                     },
                     e))
            return false;
        if (!found || meta.cols[1] != "active" ||
            meta.cols[6] != hex(name.data(), name.size())) {
            *e = "the index has no stored rows to checkpoint into";
            return false;
        }
        if (std::stoi(meta.cols[8]) != own_format()) {
            *e = std::string("the stored index was written in ") +
                 (g_replicated ? "standalone" : "replicated") +
                 " mode, which myvector_index_replication on this server does not match";
            return false;
        }
        if (meta.cols[7] != "1") {
            *e = g_replicated ? "the stored index is written by another server now "
                                "(index_meta.writer_uuid)"
                              : "the stored index belongs to another server (writer_uuid); "
                                "rebuild it here";
            return false;
        }
        if (std::stoull(meta.cols[2]) != at->generation ||
            std::stoull(meta.cols[3]) != at->ckpt_seq) {
            *e = "the stored index (generation " + meta.cols[2] + ", checkpoint " +
                 meta.cols[3] + ") is not the one in memory (generation " +
                 std::to_string(at->generation) + ", checkpoint " +
                 std::to_string(at->ckpt_seq) + ")";
            return false;
        }
        const std::string I = meta.cols[0], G = meta.cols[2], SEQ = meta.cols[3];
        const size_t vec_nodes = std::stoull(meta.cols[4]);
        const size_t lnk_nodes = std::stoull(meta.cols[5]);
        const size_t n = src.node_count;
        if ((at->vec_chunk_nodes != 0 && at->vec_chunk_nodes != vec_nodes) ||
            (at->lnk_chunk_nodes != 0 && at->lnk_chunk_nodes != lnk_nodes)) {
            *e = "the stored index's chunk sizes are not the ones in memory";
            return false;
        }
        if (!delta.empty() && (vec_nodes == 0 || lnk_nodes == 0)) {
            *e = "stored index has an invalid chunk size";
            return false;
        }
        /* The chunk sizes are the generation's. If max_allowed_packet was
         * lowered since its build, a chunk may no longer fit in a statement
         * (RFC-005 4.3). */
        size_t largest = std::max(vec_nodes * src.vector_record, lnk_nodes * src.link_record);
        if (!delta.empty() && largest > lim.row_limit) {
            *e = "max_allowed_packet (" + lim.map_s + ") is too small for this index's "
                 "chunks (" + std::to_string(largest) + " bytes); raise it to at least " +
                 std::to_string(2 * largest + kStatementOverhead) +
                 ", or rebuild the index to store smaller chunks";
            return false;
        }

        if (cleanup) {
            // Rows of a checkpoint that never published.
            for (const char* t : {"index_vectors", "index_links", "index_upper"})
                if (!delete_batched(s, I, t,
                                    "index_id = " + I + " AND generation = " + G +
                                        " AND version > " + SEQ,
                                    e))
                    return false;
            // Versions a checkpoint replaced but was interrupted before deleting:
            // every row that has a newer version.
            const char* keyed[][2] = {{"index_vectors", "chunk_id"},
                                      {"index_links", "chunk_id"},
                                      {"index_upper", "node_id"}};
            for (const auto& t : keyed) {
                const std::string tab = std::string("myvector.") + t[0], key = t[1];
                const std::string scope = "index_id = " + I + " AND generation = " + G;
                // In batches, each its own transaction, like delete_batched().
                unsigned long long deleted = 0;
                do {
                    /* EXISTS, not a join: each row to delete is listed once
                         * however many newer versions it has, so a full batch
                         * deletes exactly kDeleteBatch rows. */
                    if (!write_one(s, I, "DELETE FROM " + tab + " WHERE " + scope + " AND (" + key +
                                    ", version) IN (SELECT k, v FROM (SELECT o." + key +
                                    " AS k, o.version AS v FROM " + tab +
                                    " o WHERE o.index_id = " + I + " AND o.generation = " +
                                    G + " AND EXISTS (SELECT 1 FROM " + tab +
                                    " n WHERE n.index_id = o.index_id AND n.generation = "
                                    "o.generation AND n." + key + " = o." + key +
                                    " AND n.version > o.version) LIMIT " +
                                    std::to_string(kDeleteBatch) + ") x)",
                                &deleted, e))
                        return false;
                } while (deleted == (unsigned long long)kDeleteBatch);
            }
        }

        // The chunks holding changed nodes, whole, as the next version. The
        // last chunk of a generation grows as nodes are added.
        const unsigned long long next = delta.empty() ? at->ckpt_seq : at->ckpt_seq + 1;
        const std::string V = std::to_string(next);
        std::set<size_t> vset, lset;
        for (size_t node : delta.vector_nodes)
            if (node < n)
                vset.insert(node / vec_nodes);
        for (size_t node : delta.link_nodes)
            if (node < n)
                lset.insert(node / lnk_nodes);
        std::vector<size_t> vchunks(vset.begin(), vset.end()), lchunks(lset.begin(), lset.end());
        std::vector<size_t> unodes;
        Writer w{s, e, I};
        /* The source may be a copy taken earlier (RFC-005 D12): a chunk it
         * does not hold, or holds at another size, must never be written. */
        auto whole = [&](const std::string& d, size_t count, size_t record, const char* what,
                         size_t k) {
            if (d.size() == count * record)
                return true;
            *e = std::string("the checkpoint's source has ") + std::to_string(d.size()) +
                 " bytes for " + what + " chunk " + std::to_string(k) + ", expected " +
                 std::to_string(count * record);
            return false;
        };
        RowBatch vec = chunk_batch(w, lim, "index_vectors", I, G, V);
        for (size_t k : vchunks) {
            size_t count = std::min(vec_nodes, n - k * vec_nodes);
            std::string d = src.vectors(k * vec_nodes, count);
            if (!whole(d, count, src.vector_record, "vector", k) || !vec.add(k, d))
                return false;
        }
        if (!vec.flush())
            return false;
        RowBatch lnk = chunk_batch(w, lim, "index_links", I, G, V);
        for (size_t k : lchunks) {
            size_t count = std::min(lnk_nodes, n - k * lnk_nodes);
            std::string d = src.links(k * lnk_nodes, count);
            if (!whole(d, count, src.link_record, "link", k) || !lnk.add(k, d))
                return false;
        }
        if (!lnk.flush())
            return false;
        UpperWriter up{w, lim, I, G, V};
        for (size_t node : delta.upper_nodes) {
            if (node >= n)
                continue;
            std::string d = src.upper(node);
            if (d.empty())
                continue;
            if (!up.add(node, d))
                return false;
            unodes.push_back(node);
        }
        if (!up.flush() || !w.commit())
            return false;

        /* A header-only update that records nothing but earlier checkpoints'
         * own transactions stays on this server (see GraphSource::unlogged):
         * the replicas' rows keep the set of the last logged publish, which
         * describes the same graph. */
        if (g_replicated && src.unlogged && delta.empty() &&
            !s.exec("SET SESSION sql_log_bin = 0", e))
            return false;
        // Publish: exactly one row must change (ckpt_time always does).
        if (!s.exec("UPDATE myvector.index_meta SET ckpt_seq = " + V +
                        /* ckpt_chunks counts the rows of version ckpt_seq: a
                         * publish without rows leaves both as they are. */
                        (delta.empty() ? "" : ", ckpt_chunks = " + std::to_string(w.rows)) +
                        ", header = " + lit(src.header) + ", header_crc32 = " +
                        std::to_string(crc(src.header)) + ", ckpt_gtids = CONVERT(" +
                        lit(src.gtids) + " USING utf8mb4), ckpt_time = NOW(6), node_count = " +
                        std::to_string(n) + ", update_ts = " + std::to_string(src.update_ts) +
                        " WHERE index_id = " + I + " AND generation = " + G +
                        " AND ckpt_seq = " + SEQ +
                        " AND state = 'active' AND writer_uuid = @@server_uuid",
                    e))
            return false;
        if (s.affected_rows() != 1) {
            *e = "the stored index changed during the checkpoint";
            return false;
        }
        at->ckpt_seq = next;
        at->leftovers = false;
        at->vector_chunks = vchunks.size();
        at->link_chunks = lchunks.size();
        at->upper_rows = unodes.size();
        at->bytes = w.bytes;

        // Versions this checkpoint replaced. Published already: a failure here
        // leaves rows the next checkpoint's cleanup deletes.
        std::string de;
        if (!delete_older(s, "index_vectors", "chunk_id", I, G, V, vchunks, &de) ||
            !delete_older(s, "index_links", "chunk_id", I, G, V, lchunks, &de) ||
            !delete_older(s, "index_upper", "node_id", I, G, V, unodes, &de)) {
            at->leftovers = true;
            MYVEC_LOG_WARN("Index %s: replaced row versions were not deleted (%s); the "
                           "next checkpoint deletes them.",
                           name.c_str(), de.c_str());
        }
        return true;
    }

    static LoadStatus load_in(Session& s, const std::string& name, const std::string& metric,
                              int dim, const GraphSink& sink, Position* at,
                              std::string* gtids, std::string* e) {
        if (!session_setup(s, e))
            return LoadStatus::Unavailable;
        std::string problem = server_problem(s, !g_replicated);
        if (!problem.empty()) {
            *e = problem;
            /* The stored index is sound and so is the one in memory. */
            return problem.compare(0, sizeof(kGroupRefusal) - 1, kGroupRefusal) == 0
                       ? LoadStatus::Refused
                       : LoadStatus::Unavailable;
        }
        // One snapshot for every read below (REPEATABLE READ, set above).
        if (!s.exec("START TRANSACTION WITH CONSISTENT SNAPSHOT", e))
            return LoadStatus::Unavailable;
        Row meta;
        bool found = false;
        if (!s.query("SELECT index_id, state, format_version, generation, ckpt_seq, "
                     "HEX(header), header_crc32, metric, dim, vec_chunk_nodes, "
                     "lnk_chunk_nodes, node_count, HEX(index_name), update_ts, ckpt_gtids, "
                     "writer_uuid = @@server_uuid, writer_uuid, ckpt_chunks "
                     "FROM myvector.index_meta WHERE " + by_name(name),
                     [&](const Row& r) {
                         found = true;
                         meta = r;
                         return false;
                     },
                     e))
            return LoadStatus::Unavailable;
        if (!found || !readable_state(meta.cols[1]) ||
            meta.cols[12] != hex(name.data(), name.size()))
            return LoadStatus::NotSaved;
        const std::string I = meta.cols[0], G = meta.cols[3], SEQ = meta.cols[4];
        std::string header;
        const int format = std::stoi(meta.cols[2]);
        if (format != kFormatStandalone && format != kFormatReplicated) {
            *e = "stored index has format version " + meta.cols[2] + ", expected " +
                 std::to_string(kFormatStandalone) + " or " + std::to_string(kFormatReplicated);
            return LoadStatus::Failed;
        }
        /* Stored in the other mode (RFC-005 4.10): not this server's to use.
         * Rows of standalone mode are on this server only; rows of
         * replicated mode belong to a topology this server's setting says it
         * is not part of. */
        if (format != own_format()) {
            *e = g_replicated
                     ? "it was stored before myvector_index_replication was turned on; "
                       "build it again on the primary"
                     : "it was stored in replicated mode (writer " + meta.cols[16] +
                           "); set myvector_index_replication=ON here";
            return LoadStatus::Refused;
        }
        /* Another server's rows (4.10, step 3): all of the last checkpoint's
         * must have arrived, as for a checkpoint applied to a loaded graph.
         * Without one of them the previous version of that chunk would be
         * read as this checkpoint. */
        if (g_replicated && meta.cols[15] != "1") {
            /* And the requirements for following, asked here and now: with
             * a filter on one of the tables, say, the rows that are here
             * need not belong together, whatever their number. */
            std::string unmet, warning;
            if (!follower_requirements(s, &unmet, &warning, e))
                return LoadStatus::Unavailable;
            if (!unmet.empty()) {
                *e = unmet;
                return LoadStatus::Refused;
            }
            unsigned long long have = 0;
            for (const char* t : {"index_vectors", "index_links", "index_upper"}) {
                std::string c;
                if (!scalar(s, std::string("SELECT COUNT(*) FROM myvector.") + t +
                                   " WHERE index_id = " + I + " AND generation = " + G +
                                   " AND version = " + SEQ,
                            &c, e))
                    return LoadStatus::Unavailable;
                have += std::stoull(c);
            }
            const unsigned long long want = std::stoull(meta.cols[17]);
            if (have < want) {
                *e = "only " + std::to_string(have) + " of the " + std::to_string(want) +
                     " rows of checkpoint " + SEQ + " have arrived by replication";
                return LoadStatus::Refused;
            }
        }
        if (!unhex(meta.cols[5], &header) || crc(header) != std::stoul(meta.cols[6])) {
            *e = "stored index header fails its CRC check";
            return LoadStatus::Failed;
        }
        if (meta.cols[7] != metric || std::stoi(meta.cols[8]) != dim) {
            *e = "stored index has metric " + meta.cols[7] + " and dim " + meta.cols[8] +
                 ", but the column says metric " + metric + " and dim " + std::to_string(dim);
            return LoadStatus::Failed;
        }
        const size_t vec_nodes = std::stoull(meta.cols[9]);
        const size_t lnk_nodes = std::stoull(meta.cols[10]);
        const size_t n = std::stoull(meta.cols[11]);
        if (n > 0 && (vec_nodes == 0 || lnk_nodes == 0)) {
            *e = "stored index has an invalid chunk size";
            return LoadStatus::Failed;
        }
        bool sql_failed = false;  // a read failed, as opposed to bad stored data
        try {
            sink.begin(header, n, std::stoull(meta.cols[13]));
            if (!read_chunks(s, "index_vectors", "data", I, G, SEQ, n, vec_nodes,
                             g_vec_chunk_target.load(), sink.vectors, &sql_failed, e) ||
                !read_chunks(s, "index_links", "level0", I, G, SEQ, n, lnk_nodes,
                             g_lnk_chunk_target.load(), sink.links, &sql_failed, e))
                return sql_failed ? LoadStatus::Unavailable : LoadStatus::Failed;
            sink.end_level0();
            if (!read_upper(s, I, G, SEQ, n, sink.upper, &sql_failed, e))
                return sql_failed ? LoadStatus::Unavailable : LoadStatus::Failed;
            sink.finish();
        } catch (const std::exception& ex) {
            *e = ex.what();
            return LoadStatus::Failed;
        }
        at->generation = std::stoull(G);
        at->ckpt_seq = std::stoull(SEQ);
        at->vec_chunk_nodes = vec_nodes;
        at->lnk_chunk_nodes = lnk_nodes;
        at->follower = g_replicated && meta.cols[15] != "1";
        at->writer_uuid = meta.cols[16];
        *gtids = meta.cols[14];
        return LoadStatus::Ok;
    }

    /* Read chunks 0 .. ceil(n / per)-1, newest version <= seq of each, in
     * batches; every chunk must be present exactly once and pass its CRC. */
    static bool read_chunks(Session& s, const char* table, const char* col,
                            const std::string& I, const std::string& G,
                            const std::string& SEQ, size_t n, size_t per,
                            size_t chunk_bytes,
                            const std::function<void(size_t, const std::string&)>& feed,
                            bool* sql_failed, std::string* e) {
        const size_t total = n == 0 ? 0 : (n + per - 1) / per;
        size_t next = 0;  // the chunk id expected next
        // HEX doubles what the server returns; keep each result set near
        // kLoadBatchBytes. The chunk size is the generation's, read from the
        // published version of its first chunk (an older, shorter version may
        // still be there); the current target is only a fallback.
        std::string len;
        if (total > 0 &&
            scalar(s, std::string("SELECT LENGTH(") + col + ") FROM myvector." + table +
                          " WHERE index_id = " + I + " AND generation = " + G +
                          " AND chunk_id = 0 AND version <= " + SEQ +
                          " ORDER BY version DESC LIMIT 1",
                   &len, e) &&
            !len.empty())
            chunk_bytes = std::stoull(len);
        const size_t per_query =
            std::max<size_t>(1, kLoadBatchBytes / (2 * std::max<size_t>(1, chunk_bytes)));
        std::string fail;
        for (size_t a = 0; a < total; a += per_query) {
            size_t b = std::min(total, a + per_query) - 1;
            bool ok = s.query(
                std::string("SELECT chunk_id, crc32, HEX(") + col + ") FROM myvector." + table +
                    " WHERE index_id = " + I + " AND generation = " + G + " AND version <= " +
                    SEQ + " AND chunk_id BETWEEN " + std::to_string(a) + " AND " +
                    std::to_string(b) + " ORDER BY chunk_id, version DESC",
                [&](const Row& r) {
                    size_t k = std::stoull(r.cols[0]);
                    if (k + 1 == next)
                        return true;  // an older version of the chunk just read
                    if (k != next) {
                        fail = std::string(table) + ": chunk " + std::to_string(next) + " is missing";
                        return false;
                    }
                    std::string d;
                    if (!unhex(r.cols[2], &d) || crc(d) != std::stoul(r.cols[1])) {
                        fail = std::string(table) + ": chunk " + std::to_string(k) +
                               " fails its CRC check";
                        return false;
                    }
                    feed(k * per, d);
                    next = k + 1;
                    return true;
                },
                e);
            if (!ok) {
                *sql_failed = true;
                return false;
            }
            if (!fail.empty()) {
                *e = fail;
                return false;
            }
        }
        if (next != total) {
            *e = std::string(table) + ": chunk " + std::to_string(next) + " is missing";
            return false;
        }
        return true;
    }

    static bool read_upper(Session& s, const std::string& I, const std::string& G,
                           const std::string& SEQ, size_t n,
                           const std::function<void(size_t, const std::string&)>& feed,
                           bool* sql_failed, std::string* e) {
        const size_t per_query = 20000;
        long long last = -1;
        std::string fail;
        for (size_t a = 0; a < n; a += per_query) {
            size_t b = std::min(n, a + per_query) - 1;
            bool ok = s.query(
                "SELECT node_id, crc32, HEX(links) FROM myvector.index_upper WHERE index_id = " +
                    I + " AND generation = " + G + " AND version <= " + SEQ +
                    " AND node_id BETWEEN " + std::to_string(a) + " AND " + std::to_string(b) +
                    " ORDER BY node_id, version DESC",
                [&](const Row& r) {
                    long long node = std::stoll(r.cols[0]);
                    if (node == last)
                        return true;  // older version
                    std::string d;
                    if (!unhex(r.cols[2], &d) || crc(d) != std::stoul(r.cols[1])) {
                        fail = "index_upper: node " + r.cols[0] + " fails its CRC check";
                        return false;
                    }
                    feed((size_t)node, d);
                    last = node;
                    return true;
                },
                e);
            if (!ok) {
                *sql_failed = true;
                return false;
            }
            if (!fail.empty()) {
                *e = fail;
                return false;
            }
        }
        // Rows past the node count are rejected by the index (node out of range).
        bool extra = false;
        if (!s.query("SELECT 1 FROM myvector.index_upper WHERE index_id = " + I +
                         " AND generation = " + G + " AND version <= " + SEQ +
                         " AND node_id >= " + std::to_string(n) + " LIMIT 1",
                     [&](const Row&) {
                         extra = true;
                         return false;
                     },
                     e)) {
            *sql_failed = true;
            return false;
        }
        if (extra) {
            *e = "index_upper: a row names a node past the node count";
            return false;
        }
        return true;
    }
};

InnoDbIndexStore g_store;

}  // namespace

IndexStore* index_store() { return &g_store; }

void set_replicated(bool on) { g_replicated = on; }
bool replicated() { return g_replicated; }

bool set_chunk_targets(size_t vec_bytes, size_t lnk_bytes) {
    if (vec_bytes < kMinChunkBytes || vec_bytes > kMaxChunkBytes ||
        lnk_bytes < kMinChunkBytes || lnk_bytes > kMaxChunkBytes)
        return false;
    g_vec_chunk_target = vec_bytes;
    g_lnk_chunk_target = lnk_bytes;
    return true;
}

}  // namespace myvector_store
