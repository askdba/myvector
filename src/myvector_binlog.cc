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
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <memory>
#include <map>
#include <regex>
#include <sstream>
#include <utility>
#include <vector>

// #include <boost/lockfree/queue.hpp>
#include "compression.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include "libbinlogevents/include/codecs/factory.h"
#include "libbinlogevents/include/compression/factory.h"
#include "libbinlogevents/include/trx_boundary_parser.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include "my_byteorder.h"
#include "my_dbug.h"
#include "my_default.h"
#include "my_dir.h"
#include "my_io.h"
#include "my_macros.h"
#include "my_time.h"
#include "mysql_version.h"  // MYSQL_VERSION_ID
#include "prealloced_array.h"
#include "print_version.h"
#include "scope_guard.h"
#include "sql/binlog_reader.h"
#include "sql/log_event.h"
#include "sql/rpl_constants.h"
#include "sql/rpl_gtid.h"
#include "sql_common.h"
#include "sql_string.h"
#include "typelib.h"

#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mysql/plugin.h"
#include "mysql/service_my_plugin_log.h"
#include "myvector.h"

// using namespace std; - Removed for code quality
using std::condition_variable;
using std::getline;
using std::list;
using std::lock_guard;
using std::map;
using std::mutex;
using std::string;
using std::thread;
using std::unique_lock;
using std::vector;

extern MYSQL_PLUGIN gplugin;
extern std::atomic<bool> shutdown_binlog_thread;
extern MYSQL* binlog_mysql_conn;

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

#define debug_print(...)                                                       \
    my_plugin_log_message(&gplugin, MY_INFORMATION_LEVEL, __VA_ARGS__)
#define info_print(...)                                                        \
    my_plugin_log_message(&gplugin, MY_INFORMATION_LEVEL, __VA_ARGS__)
#define error_print(...)                                                       \
    my_plugin_log_message(&gplugin, MY_ERROR_LEVEL, __VA_ARGS__)
#define warning_print(...)                                                     \
    my_plugin_log_message(&gplugin, MY_WARNING_LEVEL, __VA_ARGS__)
#include "myvectorutils.h"

extern char* myvector_index_dir;

/// Format_description_event glob_description_event(BINLOG_VERSION,
/// server_version);

void myvector_table_op(const string& dbname,
                       const string& tbname,
                       const string& cname,
                       KeyTypeInteger pkid,
                       vector<unsigned char>& vec,
                       const string& binlogfile,
                       const size_t& pos,
                       bool isDelete = false,
                       const MyVectorGtid* gtid = nullptr,
                       bool replay = false);
string myvector_find_earliest_binlog_file();

typedef struct {
    string dbName_;
    string tableName_;
    string columnName_;
    vector<unsigned char> vec_;
    unsigned int veclen_;  // bytes
    KeyTypeInteger pkid_;
    string binlogFile_;
    size_t binlogPos_;
    bool delete_ = false;  // remove pkid_ from the index (online DELETE/UPDATE)
} VectorIndexUpdateItem;

typedef struct {
    string vectorColumn;
    int idColumnPosition;
    int vecColumnPosition;
} VectorIndexColumnInfo;

// boost::lockfree::queue<VectorIndexUpdateItem*> gqueue(128); /* FUTURE */

/* Simple Queue class for single producer-multiple consumer pattern. This
 * implementation currently uses std::mutex & std::cv. Rework later to use
 * boost::lockfree::queue<> if scalability issues hit.
 */
class EventsQ {
public:
    void enqueue(VectorIndexUpdateItem* item) {
        lock_guard lk(m_);
        items_.push_back(item);
        cv_.notify_one();
    }
    VectorIndexUpdateItem* dequeue() {
        std::unique_lock lk(m_);
        cv_.wait(lk, [this] { return !items_.empty(); });

        VectorIndexUpdateItem* next = items_.front();
        items_.pop_front();
        inflight_++;
        return next;  // consumer to call delete, then done()
    }
    /* consumer has finished applying an item returned by dequeue() */
    void done() {
        lock_guard lk(m_);
        inflight_--;
    }
    /* true when nothing is queued AND no consumer is still applying an item:
     * a checkpoint must not advance an index's binlog position past an item a
     * worker has dequeued but not yet applied, or myvector_table_op() would
     * then skip that item as already applied. */
    bool empty() {
        lock_guard lk(m_);
        return items_.empty() && inflight_ == 0;
    }

private:
    mutex m_;
    condition_variable cv_;
    list<VectorIndexUpdateItem*> items_;
    size_t inflight_ = 0;
};

/* One queue per worker thread. A key always goes to the same queue, so the
 * changes to one row are applied in binlog order: a DELETE and a re-INSERT of
 * the same key must not be applied by two workers in the opposite order (#194).
 */
class ShardedEventsQ {
public:
    /* Called once, before the worker threads start. */
    void resize(size_t n) {
        lock_guard lk(m_);
        if (n < 1)
            n = 1;
        if (shards_.size() == n)
            return;
        shards_.clear();
        for (size_t i = 0; i < n; i++)
            shards_.push_back(std::make_unique<EventsQ>());
    }
    EventsQ& shard(size_t i) {
        lock_guard lk(m_);
        return *shards_[i % shards_.size()];
    }
    void enqueue(VectorIndexUpdateItem* item) {
        lock_guard lk(m_);
        shards_[item->pkid_ % shards_.size()]->enqueue(item);
    }
    /* true when every queue is empty and no worker is applying an item */
    bool empty() {
        lock_guard lk(m_);
        for (auto& q : shards_)
            if (!q->empty())
                return false;
        return true;
    }

private:
    mutex m_;
    vector<std::unique_ptr<EventsQ>> shards_ = [] {
        vector<std::unique_ptr<EventsQ>> v;
        v.push_back(std::make_unique<EventsQ>());
        return v;
    }();
};

ShardedEventsQ gqueue_;

// map from db.table to <col1,col2,...>. Usually table will have a single
// vector column. But MyVector supports multiple vector index in 1 table.
mutex binlog_stream_mutex_;
map<string, VectorIndexColumnInfo> g_OnlineVectorIndexes;
string currentBinlogFile = "";
size_t currentBinlogPos = 0;

string myvector_conn_user_id;
string myvector_conn_password;
string myvector_conn_socket;
string myvector_conn_host;
string myvector_conn_port;
mutex myvector_conn_config_mutex;

#define EVENT_HEADER_LENGTH 19

typedef struct {
    unsigned long tableId;
    std::string dbName;
    std::string tableName;
    unsigned int nColumns;
    vector<unsigned char> columnTypes;
    vector<int> columnMetadata;
    vector<unsigned char> columnUnsigned;  // 1 = UNSIGNED; empty if unknown (#204)
} TableMapEvent;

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

    memcpy(&tev.tableId, &event_buf[index], 6);
    index += 6;

    index += 2;  // flags

    int dbNameLen = (int)event_buf[index];  // single byte
    index++;
    tev.dbName = std::string((const char*)&event_buf[index], dbNameLen);

    index += (dbNameLen + 1);               // null
    int tbNameLen = (int)event_buf[index];  // single byte
    index++;
    tev.tableName = std::string((const char*)&event_buf[index], tbNameLen);
    index += (tbNameLen + 1);

    string key = tev.dbName + "." + tev.tableName;
    if (g_OnlineVectorIndexes.find(key) == g_OnlineVectorIndexes.end())
        return;  /// we don't need to parse rest of the metadata

    tev.nColumns = (unsigned int)
        event_buf[index];  // TODO - we support only <= 255 columns
    index++;

    tev.columnTypes.insert(tev.columnTypes.end(),
                           &event_buf[index],
                           &event_buf[index + tev.nColumns]);
    index += tev.nColumns;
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
                md = (unsigned int)event_buf[index];
                index++;
                break;
            case MYSQL_TYPE_BIT:
            case MYSQL_TYPE_VARCHAR:
            case MYSQL_TYPE_NEWDECIMAL:
                memcpy(&md, &event_buf[index], 2);
                index += 2;
                break;
            case MYSQL_TYPE_SET:
            case MYSQL_TYPE_ENUM:
            case MYSQL_TYPE_STRING:
                memcpy(&md, &event_buf[index], 2);
                index += 2;
                break;
            case MYSQL_TYPE_TIME2:
            case MYSQL_TYPE_DATETIME2:
            case MYSQL_TYPE_TIMESTAMP2:
                md = (unsigned int)event_buf[index];
                index++;
                break;
            default:
                md = 0;
        }  /// switch
        tev.columnMetadata.push_back(md);
    }  /// for

    parseTableMapSignedness(event_buf, event_len, index, tev);
}

/* The row events the binlog listener applies to online=Y indexes. */
enum class RowsEventKind { kWrite, kUpdate, kDelete };

/* True if the event ends with a CRC32 of the rest of it (the binlog checksum,
 * CRC-32/ISO-HDLC as in zlib). Checking the value rather than trusting the
 * FORMAT_DESCRIPTION_EVENT alone avoids trimming 4 bytes that are data. */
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
 * starting at index, and advance index past it. Returns the key column (pos1,
 * any integer type) and the vector column (pos2; vec is nullptr if it is NULL).
 * Returns false for a column type whose width is unknown, or if the event ends
 * inside the image: the caller then drops the whole event, because a misread
 * key in a DELETE or UPDATE would remove the wrong row.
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
        const unsigned int md = static_cast<unsigned int>(tev.columnMetadata[i]);
        const size_t remaining = event_len - index;
        size_t width = 0;           // value bytes after any length prefix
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
                return false;  // unknown width: cannot locate the rest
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
 * into index operations:
 *   - INSERT: insert the row's vector (rows with a NULL vector are skipped).
 *   - DELETE: delete the row's key.
 *   - UPDATE: if the key or the vector changed, delete the old key and insert
 *     the new row's vector (a key whose vector becomes NULL is only deleted).
 * Expects binlog_row_image=FULL (the default) and an integer key column;
 * other events are dropped rather than applied with misread keys (#194), and
 * counted and logged once (#205).
 */
void parseRowsEvent(const unsigned char* event_buf,
                    unsigned int event_len,
                    TableMapEvent& tev,
                    unsigned int pos1,
                    unsigned int pos2,
                    RowsEventKind kind,
                    bool maybeChecksum,
                    vector<VectorIndexUpdateItem*>& updates) {
    updates.clear();
    if (maybeChecksum && hasCrc32Trailer(event_buf, event_len))
        event_len -= 4;  // CRC32 trailer is not row data

    const unsigned int min_payload = EVENT_HEADER_LENGTH + 6 + 2 + 2;
    if (event_len < min_payload)
        return;

    unsigned int index = EVENT_HEADER_LENGTH;
    index += 6;  // table id
    index += 2;  // flags

    unsigned int extrainfo = 0;
    memcpy(&extrainfo, &event_buf[index], 2);
    index += extrainfo;

    // ncols: MySQL length-encoded integer (single byte when < 0xFB).
    if (index + 1 > event_len)
        return;
    unsigned int ncols;
    uint8_t ncols_first = event_buf[index++];
    if (ncols_first < 0xFB) {
        ncols = ncols_first;
    } else if (ncols_first == 0xFC) {
        if (index + 2 > event_len)
            return;
        ncols = (unsigned int)event_buf[index] | ((unsigned int)event_buf[index + 1] << 8);
        index += 2;
    } else {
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

    string key = tev.dbName + "." + tev.tableName;
    string columnName = g_OnlineVectorIndexes[key].vectorColumn;

    auto add = [&](KeyTypeInteger id, const unsigned char* v, unsigned int vsz,
                   bool del) {
        VectorIndexUpdateItem* item = new VectorIndexUpdateItem();
        item->dbName_ = tev.dbName;
        item->tableName_ = tev.tableName;
        item->columnName_ = columnName;
        if (v)
            item->vec_.assign(v, v + vsz);
        item->pkid_ = id;
        item->binlogFile_ = currentBinlogFile;
        item->binlogPos_ = currentBinlogPos;
        item->delete_ = del;
        updates.push_back(item);
    };
    auto drop_all = [&]() {
        for (auto* it : updates)
            delete it;
        updates.clear();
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
            drop_all();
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
            drop_all();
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
 * file and start of new binlog file. offs=true strips the 4-byte CRC32
 * trailer the event carries when the stream is checksummed (see
 * eventsHaveChecksum in myvector_binlog_loop()).
 */
void parseRotateEvent(const unsigned char* event_buf,
                      unsigned int event_len,
                      string& binlogfile,
                      size_t& binlogpos,
                      bool offs) {
    int index = EVENT_HEADER_LENGTH;
    size_t position = 0;

    memcpy(&position, &event_buf[index], sizeof(position));
    binlogpos = position;

    index += sizeof(position);

    string filename = string((const char*)&event_buf[index],
                             (event_len - index) - (4 * offs));
    binlogfile = filename;
}

/**
 * Load config file for binlog connection. Returns false if config was rejected
 * (permission check failed); caller should exit immediately. Returns true if
 * config loaded, path was empty, or file is missing (caller proceeds; empty
 * credentials will fail to connect).
 */
struct MyVectorConnConfig {
    string user_id;
    string password;
    string socket;
    string host;
    string port;
};

static void trimInPlace(string& s) {
    while (s.length() && (s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    while (s.length() && (s.front() == ' ' || s.front() == '\t'))
        s.erase(0, 1);
}

static map<string, string> parseConfigOptionsFromText(const string& content) {
    map<string, string> opts;
    std::istringstream iss(content);
    string line;
    while (std::getline(iss, line)) {
        if (line.length() && line[0] == '#')
            continue;
        size_t eq = line.find('=');
        if (eq == string::npos)
            continue;
        string k = line.substr(0, eq);
        string v = line.substr(eq + 1);
        trimInPlace(k);
        trimInPlace(v);
        if (k.length())
            opts[k] = v;  // allow empty values
    }
    return opts;
}

static void applyConfigOptions(const map<string, string>& opts) {
    auto get = [&opts](const char* key) {
        auto it = opts.find(key);
        return it != opts.end() ? it->second : string();
    };
    lock_guard<mutex> lk(myvector_conn_config_mutex);
    myvector_conn_user_id = get("myvector_user_id");
    myvector_conn_password = get("myvector_user_password");
    myvector_conn_socket = get("myvector_socket");
    myvector_conn_host = get("myvector_host");
    myvector_conn_port = get("myvector_port");
}

static MyVectorConnConfig getConfigSnapshot() {
    lock_guard<mutex> lk(myvector_conn_config_mutex);
    return MyVectorConnConfig{myvector_conn_user_id,
                              myvector_conn_password,
                              myvector_conn_socket,
                              myvector_conn_host,
                              myvector_conn_port};
}

static bool readConfigFile(const char* config_file) {
    if (!config_file || !strlen(config_file))
        return true;

    /* Open first, then fstat on fd to avoid TOCTOU race (symlink swap). */
    int fd = open(config_file, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            /* Missing file is non-fatal: proceed with empty credentials. */
            applyConfigOptions(map<string, string>{});
            return true;
        }
        error_print(
            "MyVector: cannot open config file %s (errno %d). Refusing to load.",
            config_file, errno);
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        error_print(
            "MyVector: cannot fstat config file %s (errno %d). Refusing to load.",
            config_file, errno);
        close(fd);
        return false;
    }

    /* Reject if group or world have any access (read/write/execute) */
    if ((st.st_mode & 0077) != 0) {
        error_print(
            "MyVector: config file %s has insecure permissions (group or "
            "world readable). Set to 0600 or 0400. Refusing to load.",
            config_file);
        close(fd);
        return false;
    }

    /* Reject if not owned by the process user (e.g. mysql). Skip when running
       as root (e.g. in Docker), since root can read any file. */
    if (geteuid() != 0 && st.st_uid != geteuid()) {
        error_print(
            "MyVector: config file %s is not owned by the MySQL process user. "
            "Refusing to load.",
            config_file);
        close(fd);
        return false;
    }

    /* Read file content (max 64KB for config) */
    const size_t max_size = 65536;
    size_t to_read = (st.st_size > 0 && (size_t)st.st_size < max_size)
                         ? (size_t)st.st_size
                         : (st.st_size > 0 ? max_size : 4096);
    std::string content(to_read + 1, '\0');
    ssize_t n = read(fd, &content[0], to_read);
    if (n < 0) {
        int saved_errno = errno;
        close(fd);
        error_print(
            "MyVector: cannot read config file %s (errno %d). Refusing to load.",
            config_file, saved_errno);
        return false;
    }
    close(fd);
    content.resize(n > 0 ? (size_t)n : 0);

    map<string, string> opts = parseConfigOptionsFromText(content);
    applyConfigOptions(opts);
    return true;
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
    // Headroom beyond MYVECTOR_BUFF_SIZE for the fixed SQL text plus 4
    // escaped identifiers; snprintf truncates safely if this is ever not
    // enough, it never overflows.
    char buff[2560];

    idcolpos = veccolpos = 0;

    // db/table/idcol/veccol are used as quoted SQL string literals here, not
    // identifiers: escape them for that context rather than backtick-quoting.
    string edb = escape_sql_string_literal(db);
    string etable = escape_sql_string_literal(table);
    string eidcol = escape_sql_string_literal(idcol);
    string eveccol = escape_sql_string_literal(veccol);

    snprintf(buff,
             sizeof(buff),
             q,
             edb.c_str(),
             etable.c_str(),
             eidcol.c_str(),
             eveccol.c_str());

    if (mysql_real_query(hnd, buff, strlen(buff))) {
        // TODO
    }

    MYSQL_RES* result = mysql_store_result(hnd);
    if (!result) {
        // TODO
    }

    if (mysql_num_fields(result) != 2) {
        // TODO
    }

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result))) {
        unsigned long* lengths = mysql_fetch_lengths(result);
        if (!lengths[0] || !lengths[1] || !row[0] || !row[1]) {
            // TODO
        }

        char* colname = row[0];
        char* position = row[1];

        if (!strcmp(colname, idcol))
            idcolpos = atoi(position);
        if (!strcmp(colname, veccol))
            veccolpos = atoi(position);
    }  // while

    mysql_free_result(result);

    debug_print(
        "GetBaseColumn %s %s = %d %d", idcol, veccol, idcolpos, veccolpos);

    return;
}

void myvector_open_index_impl(char* vecid,
                              char* details,
                              char* pkidcol,
                              char* action,
                              char* extra,
                              char* result,
                              bool validateAgainstSchema);

/* OpenAllOnlineVectorIndexes() - Query MYVECTOR_COLUMNS view and open/load
 * all vector indexes that have online=Y i.e updated online when DMLs are
 * done on the base table. This routine is called during plugin init.
 */
void OpenAllOnlineVectorIndexes(MYSQL* hnd) {
    /* sql/myvectorplugin.sql creates the view in the mysql schema. Querying
     * test.myvector_columns failed silently, so after a restart no online=Y
     * index was registered again and all row events were ignored (#194). */
    static const char* q = "select db,tbl,col,info from mysql.myvector_columns";

    if (mysql_real_query(hnd, q, strlen(q))) {
        error_print("Online indexes not opened: cannot read mysql.myvector_columns (%s). "
                    "Run sql/myvectorplugin.sql.",
                    mysql_error(hnd));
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

        info_print("Got index %s %s %s [%s]", dbname, tbl, col, info);

        MyVectorOptions vo(info);

        if (!vo.isValid()) {
            // TODO
            continue;
        }

        string online = vo.getOption("online");
        string idcol = vo.getOption("idcol");

        int idcolpos = 0, veccolpos = 0;
        GetBaseTableColumnPositions(
            hnd, dbname, tbl, idcol.c_str(), col, idcolpos, veccolpos);
        if (idcolpos == 0 || veccolpos == 0)
            continue;

        if (online == "y" || online == "Y") {
            char empty[1024];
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
                error_print("Online index %s not loaded: %s", vecid, result);
                continue;
            }

            snprintf(vecid, sizeof(vecid), "%s.%s", dbname, tbl);
            VectorIndexColumnInfo vc{col, idcolpos, veccolpos};
            g_OnlineVectorIndexes[vecid] = vc;
        }
    }  // while

    mysql_free_result(result);
}

/* ValidateVectorIndexRequest() - Independently confirm, from
 * information_schema, that `vecid` ("db.table.column") names a real column
 * whose comment begins with "MYVECTOR COLUMN", and (when pkidcol is
 * non-empty) that pkidcol is a real column of the same table. This mirrors
 * MYVECTOR_INDEX_INTERNAL's own checks (sql/myvectorplugin.sql) so that a
 * caller cannot bypass them by invoking myvector_search_open_udf directly
 * instead of through the validating stored procedure.
 *
 * On success, *comment is set to the column's real, authoritative comment
 * text -- the caller should use this in place of whatever "details" string
 * it was given, since that argument cannot be trusted for a direct UDF call.
 * On failure, *error is set to a message safe to return to the caller.
 */
bool ValidateVectorIndexRequest(const char* vecid,
                                const char* pkidcol,
                                string& comment,
                                string& error) {
    string vid(vecid);
    size_t p1 = vid.find('.');
    size_t p2 = (p1 == string::npos) ? string::npos : vid.find('.', p1 + 1);
    if (p1 == string::npos || p2 == string::npos) {
        error =
            "Please use the fully qualified vector column name: "
            "<database>.<table>.<column>.";
        return false;
    }
    string db = vid.substr(0, p1);
    string table = vid.substr(p1 + 1, p2 - p1 - 1);
    string column = vid.substr(p2 + 1);
    string pkid(pkidcol ? pkidcol : "");

    // MySQL identifiers are at most 64 characters / 256 bytes; reject
    // anything longer outright rather than query information_schema for a
    // name that could never legitimately match.
    constexpr size_t kMaxIdentLen = 256;
    if (db.size() > kMaxIdentLen || table.size() > kMaxIdentLen ||
        column.size() > kMaxIdentLen || pkid.size() > kMaxIdentLen) {
        error = "Vector column or id column name too long.";
        return false;
    }

    if (!readConfigFile(myvector_config_file)) {
        error = "Error loading config file for index validation.";
        return false;
    }
    MyVectorConnConfig conn_cfg = getConfigSnapshot();

    MYSQL mysql;
    mysql_init(&mysql);
    if (!mysql_real_connect(
            &mysql,
            conn_cfg.host.c_str(),
            conn_cfg.user_id.c_str(),
            conn_cfg.password.c_str(),
            NULL,
            (conn_cfg.port.length() ? atoi(conn_cfg.port.c_str()) : 0),
            conn_cfg.socket.c_str(),
            CLIENT_IGNORE_SIGPIPE)) {
        error = string("Error connecting to validate vector index request: ") +
                mysql_error(&mysql);
        return false;
    }

    string edb = escape_sql_string_literal(db);
    string etable = escape_sql_string_literal(table);
    string ecolumn = escape_sql_string_literal(column);
    string epkid = pkid.empty() ? string() : escape_sql_string_literal(pkid);

    // Sized for the fixed SQL text plus 4 escaped identifiers at their worst
    // case (kMaxIdentLen above), with headroom.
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
            error = string("Error validating vector index request: ") +
                    mysql_error(&mysql);
        }
    } else {
        error = string("Error validating vector index request: ") +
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
    size_t nRows = 0;
    size_t nZero = 0;  // zero vectors a cosine index skipped

    // Reload config at build time to avoid startup-order races where the
    // binlog thread initializes before config/init scripts are ready.
    if (!readConfigFile(myvector_config_file)) {
        snprintf(errorbuf,
                 MYVECTOR_BUFF_SIZE,
                 "Error loading config file for index build.");
        return;
    }
    MyVectorConnConfig conn_cfg = getConfigSnapshot();

    fprintf(stderr,
            "BuildMyVectorIndexSQL %s %s %s %s %s %s.\n",
            db,
            table,
            idcol,
            veccol,
            action,
            trackingColumn);

    MYSQL mysql;

    /* Use a new connection for vector index */
    mysql_init(&mysql);

    if (!mysql_real_connect(
            &mysql,
            conn_cfg.host.c_str(),
            conn_cfg.user_id.c_str(),
            conn_cfg.password.c_str(),
            NULL,
            (conn_cfg.port.length() ? atoi(conn_cfg.port.c_str()) : 0),
            conn_cfg.socket.c_str(),
            CLIENT_IGNORE_SIGPIPE)) {
        snprintf(errorbuf,
                 MYVECTOR_BUFF_SIZE,
                 "Error in new connection to build vector index : %s.",
                 mysql_error(&mysql));
        mysql_close(&mysql);
        return;
    }

    (void)mysql_autocommit(&mysql, false);

    // Identifiers below come from the caller's own column COMMENT/options and
    // the index name, not from this connection's own validated schema lookup
    // (see myvector_open_index_impl) -- quote them as identifiers so they
    // cannot break out of the generated SQL text.
    string qdb = quote_identifier(db);
    string qtable = quote_identifier(table);
    string qidcol = quote_identifier(idcol);
    string qveccol = quote_identifier(veccol);
    string qtrackcol = quote_identifier(trackingColumn);

    char query[MYVECTOR_BUFF_SIZE];

    snprintf(
        query, sizeof(query), "SET TRANSACTION ISOLATION LEVEL READ COMMITTED");
    /* Each failure below is reported and ends the build with the connection
     * closed (which also gives up the table lock). These returned without a
     * message, so the caller saw SUCCESS for a build that added no row, and a
     * query that failed went on to read a result that was not there (#399).
     * The messages are the component's. */
    if (mysql_real_query(&mysql, query, strlen(query))) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "SET isolation failed: %s",
                 mysql_error(&mysql));
        mysql_close(&mysql);
        return;
    }

    snprintf(query,
             sizeof(query),
             "LOCK TABLES %s.%s READ",
             qdb.c_str(),
             qtable.c_str());  // No DMLs during build.

    if (mysql_real_query(&mysql, query, strlen(query))) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "LOCK TABLES failed: %s",
                 mysql_error(&mysql));
        mysql_close(&mysql);
        return;
    }

    snprintf(query,
             sizeof(query),
             "SELECT %s, %s FROM %s.%s",
             qidcol.c_str(),
             qveccol.c_str(),
             qdb.c_str(),
             qtable.c_str());

    /// table has been locked, now we perform the timestamp related stuff
    unsigned long current_ts = time(NULL);

    if (!strcmp(action, "refresh") || strlen(trackingColumn)) {
        char whereClause[1024];

        /* A build does not start from the watermark of the build or refresh
         * before it: its index is reset below, which also resets the
         * watermark, once the rows are read (#399). */
        unsigned long previous_ts = strcmp(action, "build") ? vi->getUpdateTs() : 0;
        snprintf(
            whereClause,
            sizeof(whereClause),
            " WHERE unix_timestamp(%s) > %lu AND unix_timestamp(%s) <= %lu",
            qtrackcol.c_str(),
            previous_ts,
            qtrackcol.c_str(),
            current_ts);
        strcat(query, whereClause);
    }

    debug_print("Final Build Query : %s", query);

    if (mysql_real_query(&mysql, query, strlen(query))) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "Build query failed: %s",
                 mysql_error(&mysql));
        mysql_close(&mysql);
        return;
    }

    MYSQL_RES* result = mysql_store_result(&mysql);
    if (!result) {
        snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "store_result failed: %s",
                 mysql_error(&mysql));
        mysql_close(&mysql);
        return;
    }

    /* The rows are here (mysql_store_result() has read them all), so nothing
     * below fails for the connection, the lock or the query: only now does a
     * build drop the index that was there (#399). Every error above leaves
     * that index as it was, in memory and saved. */
    if (resetIndex) {
        std::string why;
        if (!resetIndex(&why)) {
            snprintf(errorbuf, MYVECTOR_BUFF_SIZE, "%.900s", why.c_str());
            mysql_free_result(result);
            mysql_close(&mysql);
            return;
        }
    }

    /* The watermark of this build or refresh, set once the rows are read: a
     * query that failed no longer moves it. (And after the reset above, which
     * sets it to 0.) */
    vi->setUpdateTs(current_ts);

    MYSQL_ROW row;

    while ((row = mysql_fetch_row(result))) {
        unsigned long* lengths;
        lengths = mysql_fetch_lengths(result);

        char* idval = row[0];
        char* vec = row[1];

        if (!lengths[0] || !lengths[1] || !idval) {
            warning_print(
                "Skipping row with NULL or empty id/vector column while "
                "building index for %s.%s.",
                db,
                table);
            continue;
        }

        /* row[1] is whatever bytes are in the tracked column of a table any
         * ordinary client with INSERT/UPDATE privilege can write to; nothing
         * here previously checked its real length against what vi's
         * dimension requires before insertVector() reads a fixed stride from
         * it (OOB read otherwise -- audit run-1). insertVector() itself
         * cannot validate this: it only receives a bare pointer, never a
         * length. */
        if (lengths[1] < MyVectorExpectedVectorBytes(vi)) {
            warning_print(
                "Skipping undersized vector (%lu bytes, need %lu) for id=%s "
                "while building index for %s.%s.",
                lengths[1],
                MyVectorExpectedVectorBytes(vi),
                idval,
                db,
                table);
            continue;
        }

        /* The online path skips these too; a build that kept them would
         * make a row's presence depend on when it was inserted (#334). */
        if (vi->isCosineMetric() && MyVectorIsZeroVector(vec, vi->getDimension())) {
            if (nZero++ < 5)
                warning_print(
                    "Skipping zero-magnitude vector for cosine index (pkid=%s) "
                    "while building index for %s.%s, row is in table but not in "
                    "index.",
                    idval,
                    db,
                    table);
            continue;
        }

        vi->insertVector(vec, 0, atol(idval));  /// dim is already known by vi
        nRows++;
    }
    if (nZero > 0)
        warning_print(
            "The build of the index for %s.%s skipped %lu zero-magnitude vectors "
            "(a cosine index cannot hold them).",
            db,
            table,
            (unsigned long)nZero);

    mysql_free_result(result);

    // Save outside the binlog mutex: this write can take seconds on a large index
    // (the caller's own comment: "expect 10GB to take 10 secs"), and holding
    // binlog_stream_mutex_ for that long would stall the binlog listener thread for
    // every other online-tracked index, not just this one.
    bool saved = vi->saveIndex(myvector_index_dir, "build");

    // Get binlog coordinates, set checkpoint id and flush

    {
        lock_guard<mutex> binlogMutex(binlog_stream_mutex_);

        vi->setLastUpdateCoordinates(currentBinlogFile, currentBinlogPos);

        if (saved) {
            snprintf(errorbuf,
                     MYVECTOR_BUFF_SIZE,
                     "SUCCESS: Index created & saved at (%s %lu)"
                     ", rows : %lu.%s",
                     currentBinlogFile.c_str(),
                     currentBinlogPos,
                     nRows,
                     nZero ? (" Skipped " + std::to_string(nZero) +
                              " zero-magnitude vectors (cosine).").c_str()
                           : "");
        } else {
            snprintf(errorbuf,
                     MYVECTOR_BUFF_SIZE,
                     "ERROR: index built but could not be saved to disk"
                     " (see the server log)");
        }

        string key = string(db) + "." + string(table);

        if (vi->supportsIncrUpdates()) {
            int idcolpos = 0, veccolpos = 0;
            GetBaseTableColumnPositions(
                &mysql, db, table, idcol, veccol, idcolpos, veccolpos);
            VectorIndexColumnInfo vc{veccol, idcolpos, veccolpos};
            g_OnlineVectorIndexes[key] = vc;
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

    }  // scope guard for binlog mutex lock

    mysql_close(&mysql);
}

void myvector_checkpoint_index(const string& dbtable,
                               const string& veccol,
                               const string& binlogFile,
                               size_t binlogPos);

/* FlushOnlineVectorIndexes - flush or checkpoint all vector indexes that
 * registered for online binlog based DML updates. This routine is currently
 * called on every binlog file rotation. Binlog global mutex should be held
 * by caller so that current binlog filename and position are locked.
 */
void FlushOnlineVectorIndexes() {
    /* first wait for the binlog event Q to drain out, including items the
     * workers have dequeued but not yet applied */
    while (1) {
        if (gqueue_.empty()) {
            break;
        }
        usleep(500 * 1000);  // 1/2 second
    }
    for (auto vi : g_OnlineVectorIndexes) {
        myvector_checkpoint_index(vi.first,
                                  vi.second.vectorColumn,
                                  currentBinlogFile,
                                  currentBinlogPos);
    }
}

void myvector_binlog_loop(int id) {
    (void)id;
    MYSQL mysql;
    auto close_binlog_mysql = [&]() {
        if (binlog_mysql_conn == &mysql) {
            mysql_close(&mysql);
            binlog_mysql_conn = nullptr;
        }
    };

    int ret;

    int connect_attempts = 0;

    if (!readConfigFile(myvector_config_file)) {
        error_print(
            "MyVector: binlog thread exiting due to config file rejection.");
        return;
    }
    MyVectorConnConfig conn_cfg = getConfigSnapshot();

    if (myvector_feature_level & 1) {
        info_print("Binlog event thread is disabled!");
        binlog_mysql_conn =
            nullptr;  // Ensure global pointer is cleared on early exit.
        return;
    }

    int cnt = 0;
    size_t nrows = 0;
    bool firstConnection = true;
    bool indexesOpened = false;
    string resumeFile;
    unsigned long long resumePos = 0;
    string lastFetchError;

    /* Outer reconnect loop. The binlog connection has a 1-second read timeout
     * (so shutdown is noticed quickly). Without heartbeats that made
     * mysql_binlog_fetch() fail whenever the server was idle for a second,
     * and the listener exited: online=Y indexes stopped updating (#166).
     * Heartbeats (below) keep an idle connection alive; on any fetch error
     * that remains (lost connection, killed dump thread, a stall longer than
     * the timeout), reconnect and resume after the last event processed.
     */
    while (!shutdown_binlog_thread.load()) {
        /* wait till mysql is open to access */
        while (1) {
            mysql_init(&mysql);
            binlog_mysql_conn = &mysql;
            unsigned int read_timeout_sec = 1;
            mysql_options(&mysql, MYSQL_OPT_READ_TIMEOUT, &read_timeout_sec);

            if (!mysql_real_connect(
                    &mysql,
                    conn_cfg.host.c_str(),
                    conn_cfg.user_id.c_str(),
                    conn_cfg.password.c_str(),
                    NULL,
                    (conn_cfg.port.length() ? atoi(conn_cfg.port.c_str()) : 0),
                    conn_cfg.socket.c_str(),
                    CLIENT_IGNORE_SIGPIPE)) {
                /// fprintf(stderr, "real connect failed %s\n",
                /// mysql_error(&mysql));
                // free the failed handle; mysql_init() runs again on retry
                string connErr = mysql_error(&mysql);
                close_binlog_mysql();
                sleep(1);
                if (shutdown_binlog_thread
                        .load()) {  // Check shutdown flag after sleep
                    // normal on server shutdown: the server ends the dump
                    // connection before it stops the plugin
                    info_print(
                        "Binlog thread shutting down during connect retry.");
                    close_binlog_mysql();
                    return;
                }
                connect_attempts++;
                if (connect_attempts > 600) {
                    error_print("MyVector binlog thread failed to connect (%s)",
                                connErr.c_str());
                    return;
                }
                continue;
            }
            connect_attempts = 0;
            break;  /// connected
        }

        /* The heartbeat period (nanoseconds) makes the server send a
         * heartbeat event every 0.5 s while there is nothing new in the
         * binlog, so an idle server does not trip the 1 s read timeout and
         * force a reconnect every second. */
        std::string initQuery =
            "SET @master_binlog_checksum = 'NONE', @source_binlog_checksum = "
            "'NONE',@net_read_timeout = 3000, @replica_net_timeout = 3000, "
            "@master_heartbeat_period = 500000000, "
            "@source_heartbeat_period = 500000000;";
        ret = mysql_real_query(&mysql, initQuery.c_str(), initQuery.length());
        if (ret)
            error_print("Binlog session setup failed: %s", mysql_error(&mysql));

        // BinlogPos bp = getMinimumBinlogReadPosition();

        /* once only: a retry after a failed mysql_binlog_open() below must
         * not load the online indexes again */
        if (!indexesOpened) {
            OpenAllOnlineVectorIndexes(&mysql);
            indexesOpened = true;
        }

        string startbinlog = resumeFile.length()
                                 ? resumeFile
                                 : myvector_find_earliest_binlog_file();

        MYSQL_RPL rpl;
        memset(&rpl, 0, sizeof(rpl));
        rpl.file_name = NULL;
        if (startbinlog.length())
            rpl.file_name = startbinlog.c_str();
        rpl.start_position = resumeFile.length() ? resumePos : 4;
        rpl.server_id = 1;
        /* Heartbeats are returned, not skipped (no MYSQL_RPL_SKIP_HEARTBEAT):
         * the client library would consume them inside mysql_binlog_fetch()
         * and never return on an idle server, so this loop could not see
         * shutdown_binlog_thread and plugin deinit would wait forever. */
        if (mysql_binlog_open(&mysql, &rpl)) {
            error_print("Binlog open failed (%s at %llu): %s",
                        startbinlog.c_str(),
                        (unsigned long long)rpl.start_position,
                        mysql_error(&mysql));
            close_binlog_mysql();
            sleep(1);
            continue;
        }

        if (firstConnection) {
            void vector_q_thread_fn(int id);
            gqueue_.resize(static_cast<size_t>(
                myvector_index_bg_threads > 0 ? myvector_index_bg_threads : 1));
            for (int i = 0; i < myvector_index_bg_threads; i++) {
                std::thread(vector_q_thread_fn, i).detach();
            }
            firstConnection = false;
        }

        TableMapEvent tev;
        /* Whether the events now being sent carry a 4-byte CRC32 trailer.
         * @source_binlog_checksum='NONE' only affects events the dump thread
         * generates itself before it has read a file: the first (fake) rotate
         * event of a connection has no CRC. Events read from a binlog file,
         * including the real rotate at its end and the fake rotate the server
         * sends for the next file, keep the checksum that file's
         * FORMAT_DESCRIPTION_EVENT declares (CRC32 with the default
         * binlog_checksum). */
        bool eventsHaveChecksum = false;
        bool backoff = false;
        while (!shutdown_binlog_thread.load()) {
            int fetch_rc = mysql_binlog_fetch(&mysql, &rpl);
            if (fetch_rc != 0) {
                if (shutdown_binlog_thread.load()) {
                    break;
                }
                /* Read timeout or a lost connection: note where to resume and
                 * reconnect (outer loop). A plain read timeout has no error
                 * text; log anything else, but only once per distinct
                 * message so a persistent failure does not flood the log. */
                {
                    string err = mysql_error(&mysql);
                    if (err.length() && err != lastFetchError) {
                        warning_print("Binlog fetch failed, reconnecting: %s",
                                      err.c_str());
                    }
                    lastFetchError = err;
                    // a server-reported error may repeat on every reconnect
                    // (e.g. a purged resume file): don't reconnect in a
                    // tight loop
                    backoff = (err.length() > 0);
                }
                {
                    lock_guard<mutex> binlogMutex(binlog_stream_mutex_);
                    if (currentBinlogFile.length()) {
                        resumeFile = currentBinlogFile;
                        resumePos = currentBinlogPos;
                    }
                }
                break;
            }
            lastFetchError.clear();
#if MYSQL_VERSION_ID >= 80400
            MYVECTOR_DIAGNOSTIC_PUSH
            MYVECTOR_IGNORE_DEPRECATED_DECLARATIONS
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
            MYVECTOR_DIAGNOSTIC_POP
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

            MyvectorLogEventType type = static_cast<MyvectorLogEventType>(
                rpl.buffer[1 + EVENT_TYPE_OFFSET]);
            unsigned long event_len = rpl.size - 1;
            const unsigned char* event_buf = rpl.buffer + 1;

            if (static_cast<int>(type) == 15) {  // FORMAT_DESCRIPTION_EVENT
                /* checksum algorithm byte precedes the 4 checksum bytes at
                 * the end of the FDE: 0 = OFF, 1 = CRC32 */
                eventsHaveChecksum =
                    (event_len > 5 && event_buf[event_len - 5] == 1);
            }

            if (type == kRotateEvent) {
                /* Every (re)connect starts with a rotate event for the file
                 * being read, so checkpoint only when the file changes (a real
                 * rotation), not once per reconnect. */
                string rotateFile;
                size_t rotatePos = 0;
                parseRotateEvent(event_buf,
                                 event_len,
                                 rotateFile,
                                 rotatePos,
                                 eventsHaveChecksum);
                if (currentBinlogFile.length() &&
                    rotateFile != currentBinlogFile) {
                    FlushOnlineVectorIndexes();
                }
                lock_guard<mutex> binlogMutex(binlog_stream_mutex_);
                currentBinlogFile = rotateFile;
                currentBinlogPos = rotatePos;
                continue;
            }
            /// fprintf(stderr, "binlog position : %s %lu (%lu)\n",
            ///        currentBinlogFile.c_str(), currentBinlogPos, currentBinlogPos
            ///        + event_len);
            {
                /* Track the position from the event header's next_log_pos
                 * (bytes 13-16) rather than adding event_len, and skip the
                 * FORMAT_DESCRIPTION_EVENT (type 15): on a reconnect in the
                 * middle of a file the server sends that file's FDE, which is
                 * not part of the stream at the resume position. Adding its
                 * length would move the resume position past a real event
                 * boundary on every reconnect. Same as the component.
                 */
                const int type_code = static_cast<int>(type);
                const bool is_fde = (type_code == 15);
                /* HEARTBEAT_LOG_EVENT (27) / _V2 (41) are not binlog events;
                 * they only keep an idle connection alive */
                const bool is_heartbeat = (type_code == 27 || type_code == 41);
                if (is_heartbeat)
                    continue;
                uint32_t next_pos_hdr = 0;
                if (!is_fde && !is_heartbeat && event_len >= 17)
                    memcpy(&next_pos_hdr, &event_buf[13], 4);
                if (next_pos_hdr != 0) {
                    lock_guard<mutex> binlogMutex(binlog_stream_mutex_);
                    currentBinlogPos = static_cast<size_t>(next_pos_hdr);
                }
            }
            if (g_OnlineVectorIndexes.size() == 0)
                continue;  // optimization!
            if (type == kTableMapEvent) {
                parseTableMapEvent(event_buf, event_len, tev);
            } else if (type == kWriteRowsEvent || type == kUpdateRowsEvent ||
                       type == kDeleteRowsEvent) {
                const RowsEventKind kind =
                    type == kWriteRowsEvent    ? RowsEventKind::kWrite
                    : type == kUpdateRowsEvent ? RowsEventKind::kUpdate
                                               : RowsEventKind::kDelete;
                string key = tev.dbName + "." + tev.tableName;
                if (g_OnlineVectorIndexes.find(key) ==
                    g_OnlineVectorIndexes.end()) {
                    continue;
                }
                int idcolpos = g_OnlineVectorIndexes[key].idColumnPosition;
                int veccolpos = g_OnlineVectorIndexes[key].vecColumnPosition;
                vector<VectorIndexUpdateItem*> updates;
                parseRowsEvent(event_buf,
                               event_len,
                               tev,
                               idcolpos - 1,
                               veccolpos - 1,
                               kind,
                               eventsHaveChecksum,
                               updates);
                nrows += updates.size();
                for (auto item : updates) {
                    gqueue_.enqueue(item);
                }
            }
            cnt++;
        }  // while (binlog_fetch)
        close_binlog_mysql();
        if (backoff && !shutdown_binlog_thread.load())
            sleep(1);
    }  // while (reconnect)
    info_print("Exiting binlog thread (%d events, %zu rows applied).", cnt, nrows);
}  // myvector_binlog_loop()

void vector_q_thread_fn(int id) {
    VectorIndexUpdateItem* item = nullptr;

    info_print("vector_q thread started %d", id);

    EventsQ& queue = gqueue_.shard(static_cast<size_t>(id));
    while (1) {
        item = queue.dequeue();
        myvector_table_op(item->dbName_,
                          item->tableName_,
                          item->columnName_,
                          item->pkid_,
                          item->vec_,
                          item->binlogFile_,
                          item->binlogPos_,
                          item->delete_);
        delete item;
        queue.done();
    }
}
