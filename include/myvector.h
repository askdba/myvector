#pragma once
/*  Copyright (c) 2024 - p3io.in / shiyer22@gmail.com */
/*
   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is also distributed with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have included with MySQL.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA
*/
#ifndef PLUGIN_MYVECTOR_H
#define PLUGIN_MYVECTOR_H

#include <condition_variable>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "myvector_gtid.h"
#include "myvector_index_store.h"

bool myvector_query_rewrite(const std::string& query,
                            std::string* rewritten_query);

/* MyVector only supports INT/BIGINT key type. 2 options for users :-

   1. Create the table with a INT primary key.
   OR
   2. If INT variant primary key is not possible, user can add a
      AUTO INCREMENT with UNIQUE index column.
*/

typedef size_t KeyTypeInteger;

/* v1 uses 4-byte floats for representing vector dimensions.
   Just by templatizing all references to FP32, MyVector can support
   FP16, 8-bit SQ etc in v2 :-

      Replace all references to FP32 with T.
      Add template<class T> before the functions/classes.
 */
typedef float FP32;

typedef void* VectorPtr;

/* parseKeyList - parse a list of row keys, as returned by e.g.
 * JSON_ARRAYAGG(id) ("[1, 2, 3]"), into 'keys'. Brackets, commas, spaces and
 * double quotes are separators. Returns false on any other character
 * (e.g. a negative or non-integer key) or a key too large for KeyTypeInteger.
 */
inline bool parseKeyList(const char* s,
                         size_t len,
                         std::unordered_set<KeyTypeInteger>& keys) {
    KeyTypeInteger cur = 0;
    bool indigit = false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            KeyTypeInteger d = (KeyTypeInteger)(c - '0');
            if (cur > (std::numeric_limits<KeyTypeInteger>::max() - d) / 10)
                return false;  /// key does not fit in KeyTypeInteger
            cur = cur * 10 + d;
            indigit = true;
        } else if (c == '[' || c == ']' || c == ',' || c == ' ' || c == '"' ||
                   c == '\t' || c == '\n' || c == '\r') {
            if (indigit)
                keys.insert(cur);
            cur = 0;
            indigit = false;
        } else {
            return false;
        }
    }
    if (indigit)
        keys.insert(cur);
    return true;
}

/* using namespace std; - Removed for code quality */

/* Where the binlog listener stands when it is between two transactions with
 * nothing queued (RFC-005 4.11): every online index's graph then holds exactly
 * the row changes before (file, pos). gtids_known: `applied` is every
 * transaction before that position. */
struct MyVectorListenerPoint {
    MyVectorGtidSet applied;
    bool gtids_known = false;
    std::string file;
    size_t pos = 0;
    /// the listener is reading again what it read before a stream restart
    /// (Phase 2c): row changes up to where it was are not given to indexes
    /// that go by position
    bool replaying = false;
};

/* Interface for various types of vector indexes. Initial design is based
 * on 2 index types - 1) KNN in-memory using vector<> and priority_queue<>
 * 2) HNSW in-memory with persistence from hnswlib.
 */
class AbstractVectorIndex {
public:
    virtual ~AbstractVectorIndex() {}

    virtual std::string getName() = 0;

    virtual std::string getType() = 0;

    virtual int getDimension() { return 0; }

    /* getOptions - the MYVECTOR column options (the COMMENT) the index was
     * opened with. MYVECTOR_INDEX_BUILD compares them with the column's current
     * options, so a table recreated with new options gets a new index (#283). */
    virtual std::string getOptions() { return ""; }

    /* getRejectedCount - rows the index refused since it was built or loaded,
     * because an HNSW graph was full (its size= reached, #285). */
    virtual unsigned long getRejectedCount() { return 0; }

    virtual bool supportsIncrUpdates() { return false; }

    virtual bool supportsPersist() { return false; }

    virtual bool supportsConcurrentUpdates() { return false; }

    virtual bool isCosineMetric() const { return false; }

    virtual bool supportsIncrRefresh() { return false; }

    /* isReady - true when the index can be searched. An HNSW index can be in
     * the collection with no graph (opened but never built or loaded, or after
     * a failed load); searching it must be refused (#265). */
    virtual bool isReady() { return false; }

    virtual bool isDirty() { return false; }

    virtual std::string getStatus() { return getName() + "<Status>"; }

    /* loadIndex - load the saved index from path, replacing any in memory.
     * With requireSaved, a missing saved index fails the load (an explicit
     * MYVECTOR_INDEX_LOAD); without it, the index starts empty (startup). */
    virtual bool loadIndex(const std::string& path, bool requireSaved = false) = 0;

    virtual bool saveIndex(const std::string& path,
                           const std::string& option = "") = 0;

    virtual bool saveIndexIncr(const std::string& path,
                               const std::string& option = "") = 0;

    /* replaced: the index is not dropped but opened again from other
     * options and built; a stored copy that is kept for other servers stays
     * (RFC-005 4.11). */
    virtual bool dropIndex(const std::string& path, bool replaced = false) = 0;

    /* hasSavedIndex - false if the index has nothing saved under path to load
     * (an explicit MYVECTOR_INDEX_LOAD then reports an error). Indexes with no
     * persistence of their own (KNN) have nothing to look for: true. */
    virtual bool hasSavedIndex(const std::string& /* path */) { return true; }

    /* storageProblem - why this index can't be built, saved or loaded with the
     * storage its options ask for, or "" (RFC-005: storage=innodb needs the
     * component, GTID mode, a writable server, and no online=Y until Phase 1b). */
    virtual std::string storageProblem() { return ""; }

    /* storageError - the last storage failure's description, or "". */
    virtual std::string storageError() { return ""; }

    /* ---- replicated mode (RFC-005 4.10) ----
     * writeProblem: why this server may not build, refresh, save or drop the
     * index (`action`) as far as its stored rows go, or "": another server
     * writes them, or they were stored in the other mode.
     * followStored: one poll of a follower. row is the index's index_meta row
     * as it is now: load the index, apply the checkpoints published since the
     * one in memory, or unload it. */
    virtual std::string writeProblem(const char* /* action */) { return ""; }
    /* Replicated mode: another server writes this index's rows. */
    virtual bool isFollower() { return false; }
    /* "generation G, checkpoint S" of the stored index in memory, or "". */
    virtual std::string storedAt() { return ""; }
    virtual void followStored(const IndexStore::Followed& /* row */,
                              const std::string& /* path */,
                              int /* wait_timeout_sec */) {}
    /* A MYVECTOR_INDEX_BUILD is over: rebuildIndex() made its graph, and the
     * build has added and saved its rows, or failed. Between the two no
     * other copy of the index is loaded in the graph's place (replicated
     * mode: the writer's, by the follower thread or a load). */
    virtual void buildEnded() {}
    /* A MYVECTOR_INDEX_REFRESH is about to add rows to the graph that is
     * there: the same holds for it, until buildEnded(). False if the graph
     * is another server's copy (this server follows the index): nothing is
     * added to that. */
    virtual bool refreshBegan() { return true; }
    /* True if the row could be followed but the column comment, as this
     * index last saw it, names files: the comment may have changed since
     * (a move to InnoDB on the writer, RFC-005 4.11) and is to be read again. */
    virtual bool followWantsComment(const IndexStore::Followed& /* row */) { return false; }
    /* Replicated mode, innodb -> file (4.11): the row of an index this
     * server writes is 'migrating_to_file' since since_epoch (0: it is not).
     * For MYVECTOR_INDEX_STATUS; and true if the index in memory is still on
     * InnoDB, which a load then moves to this server's files (a server that
     * took the index over before it had exported). */
    virtual bool noteStoredCopyKept(long long /* since_epoch */) { return false; }

    virtual bool initIndex() = 0;

    /* rebuildIndex - drop the saved files and the graph and start an empty
     * one, as a build does. Indexes that can do both in one step override it
     * so a search never sees the gap between them. */
    virtual bool rebuildIndex(const std::string& path) {
        return dropIndex(path) && initIndex();
    }

    virtual bool closeIndex() = 0;

    /* searchVectorNN - search and return 'n' Nearest Neighbours. If 'allowed'
     * is not null, only rows whose key is in that set are returned (filtered
     * search). ef_search > 0 sets the search effort for this call only (HNSW);
     * 0 uses the index's own setting.
     */
    virtual bool searchVectorNN(
        VectorPtr qvec,
        int dim,
        std::vector<KeyTypeInteger>& nnkeys,
        int n,
        const std::unordered_set<KeyTypeInteger>* allowed = nullptr,
        int ef_search = 0) = 0;

    /* insertVectortor - insert a vector into the index */
    virtual bool insertVector(VectorPtr vec, int dim, KeyTypeInteger id) = 0;

    /* deleteVector - remove the vector with this key from the index. Returns
     * false if the key is not in the index. Used for online DELETE and UPDATE.
     */
    virtual bool deleteVector(KeyTypeInteger /* id */) { return false; }

    /* startParallelBuild - User has initiated parallel index build/rebuild */
    virtual bool startParallelBuild(int nthreads) = 0;

    /* setUpdateTs - timestamp when the last index build/refresh was started */
    virtual void setUpdateTs(unsigned long ts) = 0;

    /* getUpdateTs - get timestamp when the last index build/refresh was started
     */
    virtual unsigned long getUpdateTs() = 0;

    /* getRowCount - get number of vectors present in the index */
    virtual unsigned long getRowCount() = 0;

    /* ---- online indexes stored in InnoDB (RFC-005 Phase 1b) ----
     * Such an index follows the binlog by GTID, not by file and position: it
     * knows the set of transactions its graph includes (its base set). */

    /* usesGtids - true for an online=Y index with storage=innodb. */
    virtual bool usesGtids() { return false; }

    /* setBaseGtids - the graph now includes exactly these transactions (text
     * form of a GTID set); false if the text can't be parsed. */
    virtual bool setBaseGtids(const std::string& /* text */) { return false; }

    /* getBaseGtids - false if the index has no base set (not built or loaded). */
    virtual bool getBaseGtids(MyVectorGtidSet* /* out */) { return false; }

    /* setBuiltGtids / getBuiltGtids - for an index that does not follow the
     * binlog by GTID: the server's executed set when the index was last built
     * or refreshed (text form; "" or unparsable is "not known"). It is kept
     * with an index stored in InnoDB, so a reloaded index can still tell a
     * DROP of its table that came after its build from one before (#333). */
    virtual void setBuiltGtids(const std::string& /* text */) {}
    virtual bool getBuiltGtids(MyVectorGtidSet* /* out */) { return false; }

    /* onlineInsert / onlineDelete - apply a row change from the binlog. With a
     * GTID, a usesGtids() index applies it only if that transaction is not in
     * its base set; the decision is made under the same lock a load or build
     * replaces the graph and its base set under. */
    virtual bool onlineInsert(const MyVectorGtid* /* gtid */, VectorPtr vec, int dim,
                              KeyTypeInteger id) {
        return insertVector(vec, dim, id);
    }
    virtual bool onlineDelete(const MyVectorGtid* /* gtid */, KeyTypeInteger id) {
        return deleteVector(id);
    }

    /* checkpointGtids - the binlog listener has applied every transaction in
     * `applied` and nothing is in flight: write what changed and record base
     * set + applied as the new base set. own_only: every transaction since
     * the last call changed only the stored indexes themselves (replicated
     * mode, RFC-005 4.10). */
    virtual bool checkpointGtids(const MyVectorGtidSet& /* applied */,
                                 bool /* own_only */ = false) {
        return true;
    }

    /* finishCheckpoint - wait for a checkpoint that is still being written. */
    virtual void finishCheckpoint() {}

    /* ---- moving an index between files and InnoDB (RFC-005 4.11) ----
     * noteComment: the column comment as it is now; its storage= option is the
     * backend the index should be on.
     * migrate: save the index to `target` ("innodb" or "file") and use that
     * backend from now on; the other copy stays. "" or an error.
     * migrateFinish: the comment names `target` now: remove the other copy.
     * migrationWanted / serveMigration: an online index switches when the
     * binlog listener calls serveMigration() at a MyVectorListenerPoint. */
    virtual void noteComment(const std::string& /* options */) {}
    virtual std::string migrate(const std::string& /* target */,
                                const std::string& /* path */) {
        return "storage= is for HNSW indexes; a KNN index is kept in memory only";
    }
    virtual std::string migrateFinish(const std::string& /* target */,
                                      const std::string& /* path */) {
        return "storage= is for HNSW indexes; a KNN index is kept in memory only";
    }
    virtual bool migrationWanted() { return false; }
    virtual void serveMigration(const MyVectorListenerPoint& /* at */,
                                const std::string& /* path */) {}

    /* markStale - the stored index can't be brought up to date (binlogs gone):
     * free the graph, so searches fail until the index is rebuilt. Only if
     * the index's base set is still `observed`, the one that was judged: an
     * index rebuilt or reloaded meanwhile is another graph and stays. */
    virtual void markStale(const std::string& /* why */,
                           const MyVectorGtidSet& /* observed */) {}

    /* Catch-up in memory on a follower (RFC-005 4.10, Phase 2c).
     * catchupWanted: its graph is a checkpoint the binlog listener has not
     * started its stream for yet.
     * catchupPoint: the listener is choosing where its stream starts, with
     * its queue empty; applied is what it has read so far (nullptr at its
     * first start). True if the index was waiting for it. */
    virtual bool catchupWanted() { return false; }
    virtual bool catchupPoint(const MyVectorGtidSet* /* applied */) { return false; }

    virtual void getLastUpdateCoordinates(std::string& /* file */,
                                          size_t& /* pos */) {}

    virtual void setLastUpdateCoordinates(const std::string& /* file */,
                                          const size_t& /* pos */) {}

    void lockShared() { m_mutex.lock_shared(); }
    void lockExclusive() { m_mutex.lock(); }

    void unlockShared() { m_mutex.unlock_shared(); }
    void unlockExclusive() { m_mutex.unlock(); }

    std::shared_mutex& mutex() { return m_mutex; }

private:
    mutable std::shared_mutex m_mutex;
};

class VectorIndexCollection {
public:
    AbstractVectorIndex* open(const std::string& name,
                              const std::string& options,
                              const std::string& useraction);

    AbstractVectorIndex* get(const std::string& name);

    bool close(AbstractVectorIndex* hindex);

    /* closeAndDrop - remove the index named `name` from the collection, wait
     * until no thread uses it, then delete its files under `path` and free it.
     * The caller must NOT hold the index's shared lock. Taking it out of the
     * map first (under the collection mutex) makes one caller its only owner,
     * and waiting for exclusive access without that mutex held lets other
     * index operations proceed meanwhile. If `pred` is given, it is checked on
     * the index first, atomically with taking it out, and the index is kept
     * unless it returns true -- so a caller deciding on stale information can't
     * drop an index another thread just rebuilt. Returns false if nothing was
     * dropped. Until the old index's files are gone, open() of the same name
     * waits, so a replacement can't save files the cleanup would delete. With
     * skipIfBuilding, an index a MYVECTOR_INDEX_BUILD is working on is kept.
     * replaced: see AbstractVectorIndex::dropIndex(). */
    bool closeAndDrop(const std::string& name, const std::string& path,
                      const std::function<bool(AbstractVectorIndex*)>& pred =
                          nullptr,
                      bool skipIfBuilding = false,
                      std::string* dropError = nullptr,
                      bool replaced = false);

    /* beginBuild/endBuild - a MYVECTOR_INDEX_BUILD of `name` is in progress
     * (counted, so concurrent builds nest). Call beginBuild before get(). */
    void beginBuild(const std::string& name);
    void endBuild(const std::string& name);
    /* A MYVECTOR_INDEX_BUILD of the index is running. */
    bool building(const std::string& name);

    /* names - every open index (db.table.column), a snapshot. */
    std::vector<std::string> names();
    bool has(const std::string& name);

    std::string FindEarliestBinlogFile();
    void finishCheckpoints();
    bool FindEarliestCheckpoint(std::string& binlogfile, size_t& binlogpos);

private:
    std::unordered_map<std::string, AbstractVectorIndex*> m_indexes;
    std::mutex m_mutex;
    /// names whose old index closeAndDrop() is still cleaning up; open() waits
    std::unordered_set<std::string> m_retiring;
    std::condition_variable m_retired;
    /// names with a MYVECTOR_INDEX_BUILD in progress (count per name)
    std::unordered_map<std::string, int> m_building;
};

/* Distance function for a metric name (L2, EUCLIDEAN, Cosine, IP; any case),
 * or nullptr if the name is unknown. Used by myvector_distance(). */
typedef double (*MyVectorDistanceFn)(const FP32*, const FP32*, int);
MyVectorDistanceFn myvector_distance_fn(const char* name, size_t len);

#define MYVECTOR_BUFF_SIZE 1024

/* What a MYVECTOR_INDEX_BUILD gives BuildMyVectorIndexSQL() to reset the
 * index with: drop the index that is there, in memory and saved, and start an
 * empty one. Called once, when the build has connected, locked the table and
 * read its rows, and before the first row is added: a build that fails
 * earlier has dropped nothing (#399). False: the index may not be built
 * after all; *why is the message for the caller, and nothing was dropped.
 * Empty for a refresh, which adds rows to the index that is there. */
typedef std::function<bool(std::string* why)> MyVectorBuildResetFn;

/** Bit packing for binary vectors (1 bit per dimension). */
constexpr unsigned int BITS_PER_BYTE = 8;

/* The exact byte length a full vector for this index must have: dim*sizeof(FP32)
 * for FP32-based indexes (KNN/HNSW), dim/8 bytes for HNSW_BV (bit-packed
 * Hamming vectors) -- floor, matching HammingBinaryVectorSpace::data_size_ and
 * MyVectorBVStorageLength(), the actual ground truth for how many bytes HNSW_BV
 * reads/stores per vector (both assume dim is a multiple of 8; an earlier
 * version of this helper used ceil(dim/8), which rejected every well-formed
 * vector on a dim not a multiple of 8 as "too short" -- review of audit run-1,
 * Slice 3: PR #234). Every caller that treats a raw, externally-sized buffer
 * (a UDF argument, a binlog row image, a SELECT result) as this index's fixed-
 * stride vector array must check its real length against this first -- neither
 * insertVector() nor searchVectorNN() can do so themselves, since they only see
 * a bare pointer with no length (audit run-1, Slice 3). */
/* True if every component of the vector is zero. Such a vector has no
 * direction, so a cosine index does not take it: the build, the online path
 * and the row-adding UDF all skip it the same way (#334). vec is raw column
 * bytes and may be unaligned. */
inline bool MyVectorIsZeroVector(const void* vec, int dim) {
    const unsigned char* p = static_cast<const unsigned char*>(vec);
    for (int i = 0; i < dim; i++) {
        float f;
        memcpy(&f, p + (size_t)i * sizeof(float), sizeof(float));
        if (f != 0.0f)
            return false;
    }
    return true;
}

inline unsigned long MyVectorExpectedVectorBytes(AbstractVectorIndex* vi) {
    int dim = vi->getDimension();
    /* getDimension() returning non-positive isn't reachable through ordinary
     * validated index creation, but dividing/multiplying a negative int by
     * an unsigned constant below would otherwise promote it to a huge
     * wrapped value instead of a small one -- the same signed/unsigned
     * pitfall fixed elsewhere in this audit. Fail closed (reject every
     * caller-supplied length, rather than 0, which would instead accept
     * every length) since reaching this at all means the index's own state
     * is already unexpectedly broken (review of audit run-1, Slice 3:
     * PR #234). */
    if (dim <= 0)
        return std::numeric_limits<unsigned long>::max();
    if (vi->getType() == "HNSW_BV")
        return (unsigned long)(dim / (int)BITS_PER_BYTE);
    return (unsigned long)dim * sizeof(FP32);
}

/** RAII shared-lock guard for AbstractVectorIndex. Release-only: caller
 * (get() or open()) must acquire lockShared() before returning the pointer.
 * Constructor does not acquire to avoid double-lock when used with get().
 */
class SharedLockGuard {
public:
    explicit SharedLockGuard(AbstractVectorIndex* h_index) : m_index(h_index) {}
    ~SharedLockGuard() {
        if (m_index)
            m_index->unlockShared();
    }
    SharedLockGuard(const SharedLockGuard&) = delete;
    SharedLockGuard& operator=(const SharedLockGuard&) = delete;
    SharedLockGuard(SharedLockGuard&&) = delete;
    SharedLockGuard& operator=(SharedLockGuard&&) = delete;
    /** Release without unlocking (give up ownership). Idempotent after first call. */
    void release() noexcept { m_index = nullptr; }

private:
    AbstractVectorIndex* m_index{nullptr};
};

/* The dynamic privilege that allows index administration from SQL (#387).
 * Registered when the plugin or the component starts. */
#define MYVECTOR_ADMIN_PRIVILEGE "MYVECTOR_ADMIN"

/* True if the account the calling statement runs as holds MYVECTOR_ADMIN, or
 * SUPER. Inside a stored program with SQL SECURITY DEFINER that account is the
 * definer, so a MYVECTOR_INDEX_* procedure passes for whoever may EXECUTE it;
 * a direct call of the function is checked as the caller. False when it cannot
 * be determined. Defined once per build: myvector_plugin.cc (plugin) and
 * component_src/myvector_component.cc (component). */
bool myvector_caller_is_index_admin();

/* For the *_init function of a UDF that builds, loads, changes or drops an
 * index: true, with the error in message, if the caller may not. MySQL has no
 * EXECUTE privilege for loadable functions, so each one checks for itself. */
bool myvector_refuse_index_admin_udf(const char* udf_name, char* message);

extern long myvector_index_bg_threads;
extern long myvector_feature_level;
extern char* myvector_config_file;

/* Row events the binlog listener cannot apply to an online=Y index (#205).
 * Each (table, reason) is logged as a warning once, and again after the index
 * is rebuilt or reloaded; every skip is counted, and the counts appear in
 * MYVECTOR_INDEX_STATUS as "Online events skipped". */
enum class OnlineSkipReason {
    kKeyType,      // key column is not an integer type
    kRowImage,     // binlog_row_image is not FULL: a column is missing
    kColumnCount,  // column count unreadable or not matching the table map
    kColumnType,   // a column type the parser cannot read, or a truncated event
    kIndexFull,    // the HNSW graph is full: the index's size= is reached (#285)
};
void myvector_online_skip(const std::string& db,
                          const std::string& table,
                          OnlineSkipReason why,
                          const std::string& detail);
/* "Online events skipped : N (reason: n, ...)\n" for db.table, or "" if none. */
std::string myvector_online_skip_status(const std::string& dbtable);
/* The index of db.table was rebuilt or reloaded: warn again on the next skip
 * of each reason. The counts are kept. */
void myvector_online_skip_rearm(const std::string& dbtable);

/* A DROP TABLE (table non-empty) or DROP DATABASE (table empty) at binlog
 * position (binlogfile, binlogpos) removed db.table: drop the indexes on its
 * columns (online or not) that were built before that position, in memory and
 * on disk, so a table recreated under the same name neither feeds the old graph
 * nor is searched through it (#283, #285, #288).
 * Indexes built after the DROP (on a recreated table) are kept. Returns the
 * names (db.table.column) of the indexes dropped.
 * For an index that follows the binlog by GTID (storage=innodb), "built
 * before" means the DROP's transaction, gtid, is not in its base set. */
std::vector<std::string> myvector_evict_dropped(const std::string& db,
                                                const std::string& table,
                                                const std::string& binlogfile,
                                                size_t binlogpos,
                                                const MyVectorGtid* gtid = nullptr);
/* true if an online (online=Y) index named db.table.column is open. */
bool myvector_online_index_is_open(const std::string& vecid);

/* ---- online indexes stored in InnoDB (RFC-005 Phase 1b) ---- */

/* What the binlog listener tells a load about the transactions it has read. */
enum class GtidListenerState {
    kNotRunning,  ///< no listener, or the caller is the listener: no check
    kStarting,    ///< it is choosing where to start: try again shortly
    kUnknown,     ///< it is reading the binlog but doesn't know which
                  ///< transactions precede its position: nothing can be checked
    kStreaming    ///< *seen = every transaction it has read, the open one included
};
typedef GtidListenerState (*GtidListenerFn)(MyVectorGtidSet* seen);
void myvector_set_gtid_listener(GtidListenerFn fn);
/* The connection ids of the binlog listener's own sessions on this server
 * (the current one and earlier ones), so that they are not taken for
 * replicas (RFC-005 4.8). */
typedef void (*ListenerConnIdsFn)(std::vector<unsigned long>* ids);
void myvector_set_listener_conn_ids(ListenerConnIdsFn fn);
/* RFC-005 4.8: "" or a warning for whoever stored the index `vecid` in
 * InnoDB in standalone mode while replicas are connected. options: the
 * column's MYVECTOR options. */
std::string myvector_replica_warning(const char* vecid, const char* options);

/* #380: whether the component's binlog listener is off (not configured when
 * the component started, disabled, or stopped), with the reason in *why and
 * the same in at most 37 characters in *brief (for a SIGNAL). */
typedef bool (*ListenerOffFn)(std::string* why, std::string* brief);
void myvector_set_listener_off(ListenerOffFn fn);
/* "" or a warning for whoever built or loaded the online=Y index `vecid`
 * while the listener is off: nothing applies row changes to it. options: the
 * column's MYVECTOR options. Always "" on the plugin. */
std::string myvector_online_warning(const char* vecid, const char* options);

/* The loaded indexes that follow the binlog by GTID, with their base sets. */
void myvector_gtid_indexes(std::vector<std::pair<std::string, MyVectorGtidSet>>* out);
/* The index named db.table.column can't be brought up to date: unload it.
 * (A follower's index stays, without the changes after its checkpoint.) */
void myvector_gtid_index_stale(const std::string& vecid, const std::string& why,
                               const MyVectorGtidSet& observed);
/* Catch-up on followers (RFC-005 4.10, Phase 2c): whether db.table.column is
 * an index another server writes; whether one of them waits for the listener
 * to start its stream again; and the listener's word that it is about to
 * (see AbstractVectorIndex::catchupPoint). */
bool myvector_index_follows(const std::string& vecid);
bool myvector_catchup_wanted();
void myvector_catchup_point(const MyVectorGtidSet* applied,
                            std::vector<std::string>* waiting = nullptr);
/* Checkpoint the index if it follows the binlog by GTID (see
 * AbstractVectorIndex::checkpointGtids). */
void myvector_checkpoint_index_gtids(const std::string& vecid, const MyVectorGtidSet& applied,
                                     bool own_only = false);

/* RFC-005 D12. A checkpoint of an online index stored in InnoDB copies what
 * changed and writes the copy while online updates continue, if the copy fits
 * in this many bytes (myvector_checkpoint_buffer_bytes; 0: never copy). */
constexpr size_t kDefaultCheckpointBufferBytes = 1u << 30;
constexpr unsigned long long kMaxCheckpointBufferBytes = 64ull << 30;
void myvector_set_checkpoint_buffer_bytes(size_t bytes);
/* myvector_migration_retain_seconds (RFC-005 4.11): how long the copy in
 * InnoDB is kept after a move to files in replicated mode. */
void myvector_set_migration_retain_seconds(long long seconds);
/* Wait for every checkpoint that is being written (component shutdown,
 * before the store goes away). */
void myvector_finish_checkpoints();

/* One poll of a server in replicated mode (RFC-005 4.10): follow every index
 * another server writes. For the component's follower thread only.
 * wait_timeout_sec: myvector_follower_wait_timeout. */
constexpr int kDefaultFollowerWaitTimeoutSec = 60;
void myvector_follow_stored_indexes(int wait_timeout_sec);

/* MYVECTOR_INDEX_TAKEOVER (RFC-005 4.10), in the two steps the component runs
 * around a restart of its binlog listener.
 * claim: make this server the writer of every index stored in replicated
 * mode. Returns why it was refused, or "".
 * report: load as writer what the listener's start did not, and say for
 * each index whether it resumed (one line each). */
std::string myvector_takeover_claim(unsigned long long* claimed, bool* replays_logged);
/* What the binlog listener was doing when the wait for its restart ended. */
enum class TakeoverListener {
    kStreaming,  // the online indexes are loaded and the stream's start is chosen
    kStarting,   // alive, not there yet: loading large indexes, or waiting for the server
    kOff         // not running: not configured, or it gave up (see the error log)
};
void myvector_takeover_report(bool replays_logged, TakeoverListener listener,
                              std::vector<std::string>* lines);

/* RFC-005 4.11: true if an online index waits to change backend; the listener
 * then calls myvector_serve_migrations() at its next safe point. */
bool myvector_migrations_wanted();
void myvector_serve_migrations(const MyVectorListenerPoint& at);

#endif  // PLUGIN_MYVECTOR_H
