/*
   Copyright (c) 2024 - p3io.in / shiyer22@gmail.com

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.
*/

/* Storage for indexes declared with storage=innodb (RFC-005,
 * docs/RFC-005-INNODB-INDEX-STORAGE.md). The index code hands the store its
 * graph through callbacks, so the store needs no HNSW internals. Only the
 * component build has a store; in the plugin build myvector_index_store()
 * returns nullptr and storage=innodb is refused. */

#ifndef MYVECTOR_INDEX_STORE_H
#define MYVECTOR_INDEX_STORE_H

#include <cstddef>
#include <functional>
#include <string>
#include <utility>
#include <vector>

class IndexStore {
public:
    virtual ~IndexStore() = default;

    /* What a save writes: the 96-byte graph header, the node count, the
     * size of one (vector | label) record and one level-0 link record, and
     * functions that return the records of nodes [first, first + count) and a
     * node's upper-level links (empty if it has none). */
    struct GraphSource {
        std::string header;
        size_t node_count = 0;
        size_t vector_record = 0;
        size_t link_record = 0;
        std::string metric;
        int dim = 0;
        unsigned long long update_ts = 0;  ///< refresh watermark (track= indexes)
        /// transactions the graph includes (online indexes; "" otherwise)
        std::string gtids;
        /// replicated mode, a checkpoint that changes no chunk: update the
        /// header row without logging it. Used when the only transactions
        /// since the last checkpoint were checkpoints themselves: logged, it
        /// would be a new transaction for the next one to record, without end.
        bool unlogged = false;
        std::function<std::string(size_t first, size_t count)> vectors;
        std::function<std::string(size_t first, size_t count)> links;
        std::function<std::string(size_t node)> upper;
    };

    /* What a load feeds, in this order: begin(header, node_count, update_ts),
     * node_count being the stored count the header must agree with, then every
     * vector chunk and every link chunk (first = first node of the chunk),
     * end_level0(), every upper row, finish(). Any of them may throw
     * std::exception, which fails the load. */
    struct GraphSink {
        std::function<void(const std::string& header, size_t node_count,
                           unsigned long long update_ts)>
            begin;
        std::function<void(size_t first, const std::string& data)> vectors;
        std::function<void(size_t first, const std::string& data)> links;
        std::function<void()> end_level0;
        std::function<void(size_t node, const std::string& data)> upper;
        std::function<void()> finish;
    };

    /* Which stored state a graph in memory corresponds to: the generation it
     * was saved as or loaded from, and that generation's last checkpoint. */
    struct Position {
        unsigned long long generation = 0;
        unsigned long long ckpt_seq = 0;
        /// a checkpoint published but could not delete the row versions it
        /// replaced: the next one must be asked to clean up
        bool leftovers = false;
        /// what the save or checkpoint that led here wrote, for the log
        size_t vector_chunks = 0, link_chunks = 0, upper_rows = 0, bytes = 0;
        /// nodes per vector chunk and per link chunk of the generation (0 if
        /// not known): what a caller needs to copy chunks for a checkpoint
        size_t vec_chunk_nodes = 0, lnk_chunk_nodes = 0;
        /// replicated mode (4.10), set by load(): another server writes this
        /// index's rows, named by writer_uuid; this one only reads them
        bool follower = false;
        std::string writer_uuid;
    };

    /* What changed since the stored state at a Position: ids of nodes whose
     * (vector | label), level-0 links or upper-level links differ. Sorted, no
     * duplicates. */
    struct Delta {
        std::vector<size_t> vector_nodes;
        std::vector<size_t> link_nodes;
        std::vector<size_t> upper_nodes;
        bool empty() const {
            return vector_nodes.empty() && link_nodes.empty() && upper_nodes.empty();
        }
    };

    /* Ok; NotSaved: no active stored index; Failed: the stored index is
     * invalid (bad CRC, header, links...); Unavailable: it could not be read
     * (no session, an SQL error, a lock timeout), which says nothing about the
     * stored data; Refused: it is sound, but was stored in the other mode
     * (standalone or replicated, 4.10) than this server runs in. */
    enum class LoadStatus { Ok, NotSaved, Failed, Unavailable, Refused };

    /* "" if this server can hold storage=innodb indexes, otherwise why not
     * (GTID mode off, read_only or super_read_only on: RFC-005 D11, D13). */
    virtual std::string checkServer() = 0;

    /* Write the graph as a new generation and publish it (RFC-005 4.6). *at
     * is the published position. from_file: publish it as
     * 'migrating_from_file' instead of 'active' (4.11): complete, but the
     * column comment still names the files; activate() ends that. */
    virtual bool save(const std::string& name, const GraphSource& src, Position* at,
                      std::string* err, bool from_file = false) = 0;

    /* What index_meta says about an index (4.11's load rules). */
    enum class RowState { None, Active, Dropped, MigratingFromFile, MigratingToFile };
    struct Info {
        RowState state = RowState::None;
        unsigned long long generation = 0;
        int format = 0;       ///< format_version: 1 standalone, 2 replicated
        bool writer = false;  ///< writer_uuid is this server
        /* For a row that is 'migrating_to_file': when the move was made
         * (beginToFile() writes UTC to ckpt_time), in seconds since 1970. */
        long long time_epoch = 0;
        /* A 'dropped' row that was never 'active': a move to InnoDB that was
         * taken back, or dropped before it ended. Its generation never was
         * the index, so files need not carry it (ckpt_seq 0 says so). */
        bool never_active = false;
    };
    /* False if the row could not be read (*err says why); a missing row, or a
     * missing myvector schema, is RowState::None. */
    virtual bool info(const std::string& name, Info* out, std::string* err) = 0;

    /* 'migrating_from_file' -> 'active' for this generation; true also if it
     * is active already. */
    virtual bool activate(const std::string& name, unsigned long long generation,
                          std::string* err) = 0;

    /* Read the published generation in one consistent snapshot (4.7). The
     * stored metric and dimension must match. NotSaved: no active index. On Ok,
     * *at is the position read and *gtids the set stored with it. */
    virtual LoadStatus load(const std::string& name, const std::string& metric,
                            int dim, const GraphSink& sink, Position* at,
                            std::string* gtids, std::string* err) = 0;

    /* Checkpoint (RFC-005 4.4): the stored state is at *at; write the chunks
     * and upper rows holding the nodes in delta as the next version, and
     * publish them together with src's header, node count and gtids, only if
     * the stored index is still at *at (compare-and-set). With an empty delta
     * only the header row is updated. cleanup: first delete rows a checkpoint
     * that never published may have left, and replaced row versions one that
     * was interrupted after publishing did not delete; pass true after a
     * load, after any failed checkpoint and when at->leftovers is set. On success *at is the new position; on failure
     * nothing is published and *at is unchanged. */
    virtual bool checkpoint(const std::string& name, const GraphSource& src,
                            const Delta& delta, bool cleanup, Position* at,
                            std::string* err) = 0;

    /* Tombstone the index, then delete its rows (4.11). */
    virtual bool drop(const std::string& name, std::string* err) = 0;

    /* Replicated mode, innodb -> file (4.11, step 3): 'active' ->
     * 'migrating_to_file' for this generation, and the time of it in
     * ckpt_time. The rows stay, for the followers to export, until
     * expireToFile() removes them. True also if it is in that state already. */
    virtual bool beginToFile(const std::string& name, unsigned long long generation,
                             std::string* err) = 0;

    /* Step 4: tombstone and delete the rows of every index this server
     * writes that has been 'migrating_to_file' for retain_seconds or longer.
     * removable(name, generation, overdue): the caller's word that the
     * copy may go (this server has its own files of that generation, or
     * never will); overdue: twice the time has passed. A copy it says no to
     * is kept (held). names: the indexes whose copy was removed. False if
     * one could not be done (*err); nothing is wrong if the server is not
     * writable now, it is tried again. */
    virtual bool expireToFile(
        long long retain_seconds,
        const std::function<bool(const std::string&, unsigned long long, bool)>& removable,
        std::vector<std::string>* names, std::vector<std::string>* held,
        std::string* err) = 0;

    /* True if an active saved index exists, or if that can't be told. */
    virtual bool exists(const std::string& name) = 0;

    /* ---- replicated mode (RFC-005 4.10) ----
     * With myvector_index_replication = ON the rows are written to the binlog.
     * index_meta.writer_uuid names the one server that writes an index's rows;
     * every other server is a follower of that index: it loads the rows that
     * replication brings and never writes them. A generation's format_version
     * says which mode stored it (1 standalone, 2 replicated): rows of the
     * other mode are never used, and rows stored in standalone mode are never
     * touched by a logged statement, because no other server has them. */
    virtual bool replicated() const = 0;

    /* Why this server may not do `what` to the stored rows of `name`, or "":
     * it follows another server for the index, it is a replica and the index
     * has no rows yet, the rows were stored in the other mode, the server is
     * read-only. The write itself checks again, in its own transaction. */
    enum class Write { Build, Save, Drop };
    virtual std::string writeProblem(const std::string& name, Write what) = 0;

    /* Every row of index_meta, for a follower's poll. */
    struct Followed {
        std::string name;
        RowState state = RowState::None;
        int format = 0;
        unsigned long long generation = 0, ckpt_seq = 0;
        bool writer = false;  ///< writer_uuid is this server
        std::string writer_uuid;
        long long time_epoch = 0;  ///< ckpt_time, seconds since 1970 (see Info)
    };
    virtual bool followState(std::vector<Followed>* out, std::string* err) = 0;

    /* What the checkpoints after `from` changed, read in one consistent
     * snapshot: the newest version in (from.ckpt_seq, the published ckpt_seq]
     * of every chunk and upper row that has one. */
    struct StoredDelta {
        std::string header;
        size_t node_count = 0;
        unsigned long long update_ts = 0;
        std::vector<std::pair<size_t, std::string>> vectors, links;  ///< by first node
        std::vector<std::pair<size_t, std::string>> upper;           ///< by node
        Position at;  ///< the position the delta leads to
        size_t bytes = 0;
        std::string gtids;  ///< the transactions that checkpoint includes
    };
    /* Ok; Unchanged: nothing published after `from`; NotReady: replication
     * has not brought all of the last checkpoint's rows yet (*err says how
     * many); TooLarge: more than max_bytes, load the index whole; Reload: not
     * the generation at `from` any more, or not active; Failed: a row fails
     * its CRC; Unavailable: it could not be read.
     * local: nodes the follower changed in memory since `from` (catch-up,
     * 4.10). The chunks and upper rows holding them are read as well, in
     * their newest version up to the published checkpoint, so that applying
     * the delta leaves nothing of those changes. Its upper_nodes must name
     * only nodes that have upper levels (each has a row). Reload also if one
     * of these is not stored. */
    enum class DeltaStatus { Ok, Unchanged, NotReady, TooLarge, Reload, Failed, Unavailable };
    virtual DeltaStatus loadDelta(const std::string& name, const Position& from,
                                  size_t max_bytes, const Delta& local, StoredDelta* out,
                                  std::string* err) = 0;

    /* *problem: "" if this server can follow indexes another server writes,
     * otherwise why not (4.10): parallel appliers that don't keep the commit
     * order, a replication filter on myvector.*. "" too on a server with no
     * replication channel. *warning: index rows left from standalone mode,
     * which the primary's rows for the same indexes would collide with, or
     * "". False if that could not be found out (*err). */
    virtual bool followerProblem(std::string* problem, std::string* warning,
                                 std::string* err) = 0;

    /* MYVECTOR_INDEX_TAKEOVER (4.10): make this server the writer of every
     * index stored in replicated mode, with one logged statement. *problem:
     * why it was refused (not in replicated mode, a read-only server, a
     * replication channel still configured), or "". *claimed: the rows that
     * named another server. *replays_logged: log_replica_updates is on, so
     * what replication brought is in this server's binary logs. False if it
     * could not be done (*err). */
    virtual bool takeover(std::string* problem, unsigned long long* claimed,
                          bool* replays_logged, std::string* err) = 0;

    /* RFC-005 4.8: how many other servers read this server's binary log now
     * (Binlog Dump sessions), leaving out the sessions in `own`, which are
     * MyVector's listener. False if that could not be found out (*err). */
    virtual bool replicasConnected(const std::vector<unsigned long>& own, long long* n,
                                   std::string* err) = 0;
};

/* The store, or nullptr (plugin build, or the component isn't initialized). */
IndexStore* myvector_index_store();
void myvector_set_index_store(IndexStore* store);

#endif  // MYVECTOR_INDEX_STORE_H
