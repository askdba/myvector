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

constexpr int kFormatVersion = 1;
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

/* DELETE in small batches, each its own transaction. */
bool delete_batched(Session& s, const std::string& table, const std::string& where,
                    std::string* err) {
    for (;;) {
        if (!s.exec("DELETE FROM myvector." + table + " WHERE " + where + " LIMIT " +
                        std::to_string(kDeleteBatch),
                    err))
            return false;
        /* Another batch only when this one was full: a count that is not
         * exactly the batch size, however odd, ends the loop. */
        if (s.affected_rows() != (unsigned long long)kDeleteBatch)
            return true;
    }
}

bool session_setup(Session& s, std::string* err) {
    /* Lock waits are bounded: the caller's own session may hold a lock on a
     * myvector table (LOCK TABLES, an open transaction) while it waits for this
     * thread, and the default metadata lock wait is a year. */
    /* A default schema: the multi-table DELETE of a checkpoint's cleanup
     * names its target by alias, which is resolved in the default schema. */
    return s.exec("USE myvector", err) &&
           s.exec("SET SESSION sql_log_bin = 0", err) &&
           s.exec("SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ", err) &&
           s.exec("SET SESSION autocommit = 1", err) &&
           s.exec("SET SESSION lock_wait_timeout = 120", err) &&
           s.exec("SET SESSION innodb_lock_wait_timeout = 120", err);
}

std::string server_problem(Session& s) {
    std::string err;
    std::string gtid, ro, sro;
    if (!scalar(s, "SELECT @@GLOBAL.gtid_mode", &gtid, &err) ||
        !scalar(s, "SELECT @@GLOBAL.read_only", &ro, &err) ||
        !scalar(s, "SELECT @@GLOBAL.super_read_only", &sro, &err))
        return "could not read server settings: " + err;
    if (gtid != "ON")
        return "storage=innodb needs gtid_mode=ON (it is " + gtid + ")";
    if (ro == "1" || sro == "1")
        return std::string("storage=innodb can't be used while ") +
               (sro == "1" ? "super_read_only" : "read_only") +
               " is on (RFC-005 D13); use storage=file on this server";
    return "";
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
    size_t txn = 0;    // bytes in the open transaction
    size_t rows = 0;   // rows written
    size_t bytes = 0;  // bytes written in all

    bool put(const std::string& sql, size_t bytes, size_t nrows = 1) {
        /* Commit first if this write would take the transaction past the
         * limit (a single write larger than the limit goes alone). */
        if (txn > 0 && txn + bytes > kTxnBytes && !commit())
            return false;
        if (txn == 0 && !s.exec("START TRANSACTION", e))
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

/* Delete the versions before `version` of the rows named by ids. */
bool delete_older(Session& s, const char* table, const char* id_col, const std::string& I,
                  const std::string& G, const std::string& version,
                  const std::vector<size_t>& ids, std::string* e) {
    const size_t per = 500;
    for (size_t a = 0; a < ids.size(); a += per) {
        std::string in;
        for (size_t i = a; i < std::min(ids.size(), a + per); i++)
            in += (in.empty() ? "" : ",") + std::to_string(ids[i]);
        if (!s.exec(std::string("DELETE FROM myvector.") + table + " WHERE index_id = " + I +
                        " AND generation = " + G + " AND " + id_col + " IN (" + in +
                        ") AND version < " + version,
                    e))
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
                problem = server_problem(s);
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
                if (!s.query("SELECT state, generation, HEX(index_name) FROM "
                             "myvector.index_meta WHERE " + by_name(name),
                             [&](const Row& r) {
                                 state = r.cols[0];
                                 gen = r.cols[1];
                                 stored_name = r.cols[2];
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
                                " AND state = 'migrating_from_file'",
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
                 * checkpoint would refuse them. */
                std::string we;
                if (status == LoadStatus::Ok &&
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
                std::string id, stored_name;
                if (!s.query("SELECT index_id, HEX(index_name) FROM myvector.index_meta "
                             "WHERE " + by_name(name),
                             [&](const Row& r) {
                                 id = r.cols[0];
                                 stored_name = r.cols[1];
                                 return false;
                             },
                             e))
                    return false;
                if (id.empty() || stored_name != hex(name.data(), name.size()))
                    return true;  // nothing stored under this exact name
                // Tombstone first: the index is gone at once and keeps its
                // generation counter (RFC-005 4.11).
                if (!s.exec("UPDATE myvector.index_meta SET state = 'dropped' WHERE index_id = " +
                                id,
                            e))
                    return false;
                for (const char* t : {"index_vectors", "index_links", "index_upper"})
                    if (!delete_batched(s, t, "index_id = " + id, e))
                        return false;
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

private:
    /* Two saves of one index never overlap: every store job runs on the single
     * storage thread, one at a time, so generation allocation, cleanup of
     * leftovers and publication can't interleave with another build's. */
    static bool save_in(Session& s, const std::string& name, const GraphSource& src,
                        Position* at, std::string* e, bool from_file) {
        if (!session_setup(s, e))
            return false;
        std::string problem = server_problem(s);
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
        //    restore has another server's).
        std::string id, gen, stored_name;
        if (!s.exec("START TRANSACTION", e))
            return false;
        bool found = false;
        if (!s.query("SELECT index_id, generation, HEX(index_name) FROM myvector.index_meta "
                     "WHERE " + by_name(name) + " FOR UPDATE",
                     [&](const Row& r) {
                         found = true;
                         id = r.cols[0];
                         gen = r.cols[1];
                         stored_name = r.cols[2];
                         return false;
                     },
                     e))
            return false;
        if (found && stored_name != hex(name.data(), name.size())) {
            *e = "another index already uses this name's hash slot";
            s.exec("ROLLBACK", nullptr);
            return false;
        }
        if (!found) {
            if (!s.exec("INSERT INTO myvector.index_meta (index_name, name_sha256, state, "
                        "format_version, generation, ckpt_seq, ckpt_chunks, header, "
                        "header_crc32, metric, dim, vec_chunk_nodes, lnk_chunk_nodes, "
                        "ckpt_gtids, writer_uuid, ckpt_time, node_count, update_ts) VALUES (" +
                            lit(name) + ", UNHEX(SHA2(" + lit(name) + ", 256)), 'dropped', " +
                            std::to_string(kFormatVersion) +
                            ", 0, 0, 0, '', 0, '', 0, 0, 0, '', @@server_uuid, NOW(6), 0, 0)",
                        e) ||
                !scalar(s, "SELECT LAST_INSERT_ID()", &id, e))
                return false;
            gen = "0";
        } else if (!s.exec("UPDATE myvector.index_meta SET writer_uuid = @@server_uuid "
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
            if (!delete_batched(s, t, "index_id = " + I + " AND generation >= " + G, e))
                return false;

        // 3. Write every chunk and upper row as version 1 of generation g, in
        //    bounded transactions.
        Writer w{s, e};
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
                        std::to_string(kFormatVersion) + ", header = " + lit(src.header) +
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
            if (!delete_batched(s, t, "index_id = " + I + " AND generation < " + G, &de)) {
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
        std::string problem = server_problem(s);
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
                     "lnk_chunk_nodes, HEX(index_name), writer_uuid = @@server_uuid "
                     "FROM myvector.index_meta WHERE " + by_name(name),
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
        if (meta.cols[7] != "1") {
            *e = "the stored index belongs to another server (writer_uuid); rebuild it here";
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
                if (!delete_batched(s, t,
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
                do {
                    /* EXISTS, not a join: each row to delete is listed once
                         * however many newer versions it has, so a full batch
                         * deletes exactly kDeleteBatch rows. */
                    if (!s.exec("DELETE FROM " + tab + " WHERE " + scope + " AND (" + key +
                                    ", version) IN (SELECT k, v FROM (SELECT o." + key +
                                    " AS k, o.version AS v FROM " + tab +
                                    " o WHERE o.index_id = " + I + " AND o.generation = " +
                                    G + " AND EXISTS (SELECT 1 FROM " + tab +
                                    " n WHERE n.index_id = o.index_id AND n.generation = "
                                    "o.generation AND n." + key + " = o." + key +
                                    " AND n.version > o.version) LIMIT " +
                                    std::to_string(kDeleteBatch) + ") x)",
                                e))
                        return false;
                } while (s.affected_rows() == (unsigned long long)kDeleteBatch);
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
        Writer w{s, e};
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

        // Publish: exactly one row must change (ckpt_time always does).
        if (!s.exec("UPDATE myvector.index_meta SET ckpt_seq = " + V +
                        ", ckpt_chunks = " + std::to_string(w.rows) + ", header = " +
                        lit(src.header) + ", header_crc32 = " +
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
        std::string problem = server_problem(s);
        if (!problem.empty()) {
            *e = problem;
            return LoadStatus::Unavailable;
        }
        // One snapshot for every read below (REPEATABLE READ, set above).
        if (!s.exec("START TRANSACTION WITH CONSISTENT SNAPSHOT", e))
            return LoadStatus::Unavailable;
        Row meta;
        bool found = false;
        if (!s.query("SELECT index_id, state, format_version, generation, ckpt_seq, "
                     "HEX(header), header_crc32, metric, dim, vec_chunk_nodes, "
                     "lnk_chunk_nodes, node_count, HEX(index_name), update_ts, ckpt_gtids "
                     "FROM myvector.index_meta WHERE " + by_name(name),
                     [&](const Row& r) {
                         found = true;
                         meta = r;
                         return false;
                     },
                     e))
            return LoadStatus::Unavailable;
        if (!found || meta.cols[1] != "active" ||
            meta.cols[12] != hex(name.data(), name.size()))
            return LoadStatus::NotSaved;
        const std::string I = meta.cols[0], G = meta.cols[3], SEQ = meta.cols[4];
        std::string header;
        if (std::stoi(meta.cols[2]) != kFormatVersion) {
            *e = "stored index has format version " + meta.cols[2] + ", expected " +
                 std::to_string(kFormatVersion);
            return LoadStatus::Failed;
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

bool set_chunk_targets(size_t vec_bytes, size_t lnk_bytes) {
    if (vec_bytes < kMinChunkBytes || vec_bytes > kMaxChunkBytes ||
        lnk_bytes < kMinChunkBytes || lnk_bytes > kMaxChunkBytes)
        return false;
    g_vec_chunk_target = vec_bytes;
    g_lnk_chunk_target = lnk_bytes;
    return true;
}

}  // namespace myvector_store
