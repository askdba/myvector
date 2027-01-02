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

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <iomanip>
#include <list>
#include <memory>
#include <mutex>
#include <queue>
#include <regex>
#include <set>
#include <shared_mutex>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsuggest-override"
#endif

#ifdef _WIN32
#define PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define PLUGIN_EXPORT extern "C"
#endif

#include <ctime>

#ifdef _WIN32
#include <io.h>
#include <string.h>
#define myvector_unlink(path) _unlink(path)
#define myvector_strcasecmp(s1, s2) _stricmp((s1), (s2))
#else
#include <fcntl.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#define myvector_unlink(path) unlink(path)
#define myvector_strcasecmp(s1, s2) strcasecmp((s1), (s2))
#endif

#include "mysql.h"
#include "mysql/plugin.h"
#include "mysql/udf_registration_types.h"
#include "mysql_version.h"
#include "myvector.h"
#include "myvector_errors.h"

#include "myvector_log.h"

// using namespace std; - Removed for code quality
using std::atomic;
using std::current_exception;
using std::endl;
using std::exception_ptr;
using std::getline;
using std::ifstream;
using std::list;
using std::lock_guard;
using std::map;
using std::min;
using std::mutex;
using std::pair;
using std::priority_queue;
using std::regex;
using std::regex_search;
using std::reverse;
using std::set;
using std::shared_lock;
using std::shared_mutex;
using std::string;
using std::stringstream;
using std::thread;
using std::to_string;
using std::unique_lock;
using std::unordered_map;
using std::unordered_set;
using std::vector;

#include <mysql/components/component_implementation.h>
#include <mysql/components/my_service.h>
#include <mysql/components/services/mysql_string.h>
#include <mysql/components/services/udf_metadata.h>

#include "hnswdisk.h"
#include "hnswlib.h"
#include "my_checksum.h"
#include "myvectorutils.h"
#include "myvector_index_store.h"

#ifndef MYVECTOR_COMPONENT_BUILD
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_udf_metadata);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_string_converter);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_string_factory);

#include <mysql/service_plugin_registry.h>

extern my_service<SERVICE_TYPE(mysql_udf_metadata)>* h_udf_metadata_service;
#endif

#ifndef MYVECTOR_COMPONENT_BUILD
#include "my_sys.h"
#include "mysqld_error.h"
#endif

/* Fail the whole statement from a UDF's row function, with a message. Setting
 * *error alone is not enough: MySQL then returns NULL for this row and every
 * later row of the statement, without saying why (#170). The component build
 * uses its own copies of these UDFs (component_src/myvector_udf_service.cc). */
#ifndef MYVECTOR_COMPONENT_BUILD
#define MYVECTOR_UDF_FAIL(fn, ...)                                             \
    do {                                                                       \
        char udf_fail_msg_[256];                                               \
        snprintf(udf_fail_msg_, sizeof(udf_fail_msg_), __VA_ARGS__);           \
        my_error(ER_UDF_ERROR, MYF(0), fn, udf_fail_msg_);                     \
    } while (0)
#else
#define MYVECTOR_UDF_FAIL(fn, ...) \
    do {                           \
    } while (0)
#endif

#define SET_UDF_ERROR_AND_RETURN(...)                                          \
    {                                                                          \
        MYVEC_LOG_ERROR(__VA_ARGS__);                                          \
        *error = 1;                                                            \
        return (result);                                                       \
    }

class AbstractVectorIndex;

/* Each serialized vector has 4 bytes of metadata.
 * Byte 1 - MyVector vector format version
 * Byte 2 - Native datatype of vector elements. e.g FP32, FP16 etc
 * Byte 3 - Unused
 * Byte 4 - Unused
 */

static const unsigned int MYVECTOR_VERSION_V1 = 0x01;

static const unsigned int MYVECTOR_VECTOR_FP32 = 0x01;

static const unsigned int MYVECTOR_VECTOR_FP16 = 0x02;

static const unsigned int MYVECTOR_VECTOR_BV = 0x04;

#define MYVECTOR_V1_FP32_METADATA                                              \
    ((MYVECTOR_VECTOR_FP32 << 8) | MYVECTOR_VERSION_V1)

#define MYVECTOR_V1_BV_METADATA                                                \
    ((MYVECTOR_VECTOR_BV << 8) | MYVECTOR_VERSION_V1)

/* Maximum length of string that can be passed to myvector_construct(). */

static const unsigned int MYVECTOR_CONSTRUCT_MAX_LEN = 128000;

/* Maximum buffer space for return value of myvector_display().
   e.g 3072 dimensions x 23 characters for each dimension = 70kb string
 */
static const unsigned int MYVECTOR_DISPLAY_MAX_LEN = 128000;

/* Default precision for float output in myvector_display() */
static const unsigned int MYVECTOR_DISPLAY_DEF_PREC = 7;

/* Overhead per MYVECTOR column value - 4 bytes for checksum and
   4 bytes for metadata. Overhead disabled if we are using MySQL's VECTOR
 */
#if MYSQL_VERSION_ID >= 90000
static const unsigned int MYVECTOR_COLUMN_EXTRA_LEN = 0;
#else
static const unsigned int MYVECTOR_COLUMN_EXTRA_LEN = 8;
#endif

/* Default number of neighbours to return by myvector_ann_set() */
static const unsigned int MYVECTOR_DEFAULT_ANN_RETURN_COUNT = 10;

/* Filtered search: up to this many allowed rows, HNSW indexes compute exact
 * distances over the allowed rows instead of walking the graph.
 */
static const size_t MYVECTOR_FILTER_EXACT_THRESHOLD = 10000;

/* Max number of neighbours that can be retrieved in single myvector_ann_set()
 */
static const unsigned int MYVECTOR_MAX_ANN_RETURN_COUNT = 10000;

/* Max ef_search a caller can request for myvector_ann_set(). Unlike nn (just
 * above), nothing bounded this before: ef gates searchBaseLayerST's two
 * candidate-queue size limits, so an arbitrarily large value makes both
 * structurally unreachable and the HNSW graph walk degrades to visiting every
 * reachable node for a single query (audit run-1, Slice 5). */
static const unsigned int MYVECTOR_MAX_EF_SEARCH = 10000;

/* Buffer for the myvector_ann_set() result: up to MYVECTOR_MAX_ANN_RETURN_COUNT
 * keys of up to 20 digits, a comma after each, the brackets and a NUL.
 */
static const unsigned int MYVECTOR_ANN_SET_MAX_LEN =
    MYVECTOR_MAX_ANN_RETURN_COUNT * 21 + 3;

/* Basic check for validity of index last update timestamp > '01-01-2024' */
static const unsigned long MYVECTOR_MIN_VALID_UPDATE_TS = 1704047400;

/* Parallel threads are started after 100K vectors + keys have been batch'ed up
 */
static const unsigned int HNSW_PARALLEL_BUILD_UNIT_SIZE = 100000;

extern char* myvector_index_dir;
extern long myvector_feature_level;

char* latin1 = const_cast<char*>("latin1");

const set<string> MYVECTOR_INDEX_TYPES{"KNN", "HNSW", "HNSW_BV"};

/* Thread-local storage for distances from last ANN search.
 * Using a static thread_local object avoids manual memory management
 * and prevents memory leaks. The map is automatically constructed
 * on first use per thread and destroyed when the thread exits.
 */
static thread_local unordered_map<KeyTypeInteger, double> tls_distances_map;
static thread_local unordered_map<KeyTypeInteger, double>* tls_distances =
    &tls_distances_map;

/* isValidIndexType - KNN, HNSW or HNSW_BV, in any case */
inline bool isValidIndexType(string indextype) {
    transform(indextype.begin(), indextype.end(), indextype.begin(),
              [](unsigned char c) { return static_cast<char>(toupper(c)); });
    return (MYVECTOR_INDEX_TYPES.find(indextype) != MYVECTOR_INDEX_TYPES.end());
}

inline int MyVectorStorageLength(int dim) {
    return (dim * sizeof(FP32)) + MYVECTOR_COLUMN_EXTRA_LEN;
}

inline int MyVectorDimFromStorageLength(int length) {
    return (length - MYVECTOR_COLUMN_EXTRA_LEN) / sizeof(FP32);
}

inline int MyVectorBVStorageLength(int dim) {
    return (dim / BITS_PER_BYTE) + MYVECTOR_COLUMN_EXTRA_LEN;
}

inline int MyVectorBVDimFromStorageLength(int length) {
    return (length - MYVECTOR_COLUMN_EXTRA_LEN) * BITS_PER_BYTE;
}

/* Compute L2/Eucliean squared distance via optimized function from hnswlib */
double computeL2Distance(const FP32* __restrict v1,
                         const FP32* __restrict v2,
                         int dim) {
    hnswlib::L2Space sp(dim);
    hnswlib::DISTFUNC<FP32> distfn;
    double dist = 0.0;
    size_t sdim = dim;

    if (v1 && v2 && dim) {
        distfn = sp.get_dist_func();
        dist = distfn(v1, v2, &sdim);
    }

    return dist;
}

/* Compute InnerProduct distance via optimized function from hnswlib */
double computeIPDistance(const FP32* __restrict v1,
                         const FP32* __restrict v2,
                         int dim) {
    hnswlib::InnerProductSpace sp(dim);
    hnswlib::DISTFUNC<FP32> distfn;
    double dist = 0.0;
    size_t sdim = dim;

    if (v1 && v2 && dim) {
        distfn = sp.get_dist_func();
        dist = distfn(v1, v2, &sdim);
    }

    return dist;
}

/* Compute Cosine distance using standard formula.
 *
 * This is the HNSW search/build hot loop for the Cosine metric (it does NOT go
 * through hnswlib's InnerProduct in space_ip.h). Like L2Sqr it is a float
 * reduction that GCC will not auto-vectorize at -O3 (FP non-associativity), so
 * on arm64 it ran fully scalar -- the dominant cost of a 290k x 256 cosine build
 * (~725s). Accumulate in float (4-wide NEON vs 2-wide double) and enable the
 * same scoped reassociation flags as L2Sqr; the final norm/divide stays double
 * for accuracy. Scoped via push_options/pop_options; no finite-math assumption. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize("O3", "tree-vectorize", "associative-math", "no-signed-zeros", "no-trapping-math")
#endif
double computeCosineDistance(const FP32* __restrict v1,
                             const FP32* __restrict v2,
                             int dim) {
    float v1v2 = 0.0f, normv1 = 0.0f, normv2 = 0.0f;

    for (int i = 0; i < dim; i++) {
        v1v2 += (v1[i] * v2[i]);
        normv1 += (v1[i] * v1[i]);
        normv2 += (v2[i] * v2[i]);
    }

    double dist = 0.0;
    double t = sqrt((double)normv1 * (double)normv2);
    if (t)
        dist = (double)v1v2 / t;

    return (1 - dist);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif

MyVectorDistanceFn myvector_distance_fn(const char* name, size_t len) {
    std::string m(name ? name : "", name ? len : 0);
    std::transform(m.begin(), m.end(), m.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (m == "l2" || m == "euclidean")
        return computeL2Distance;
    if (m == "cosine")
        return computeCosineDistance;
    if (m == "ip")
        return computeIPDistance;
    return nullptr;
}

float computeCosineDistanceFn(const void* __restrict v1,
                              const void* __restrict v2,
                              const void* __restrict qty_ptr) {
    size_t qty = *((const size_t*)qty_ptr);  /// dimension of the vector
    return (float)computeCosineDistance(
        (const FP32*)v1, (const FP32*)v2, (int)qty);
}

class AngularDistanceSpace : public hnswlib::SpaceInterface<float> {
    hnswlib::DISTFUNC<float> fstdistfunc_;
    size_t data_size_;
    size_t dim_;

public:
    AngularDistanceSpace(size_t dim) {
        fstdistfunc_ = computeCosineDistanceFn;
        dim_ = dim;
        data_size_ = dim * sizeof(float);
    }

    size_t get_data_size() { return data_size_; }

    hnswlib::DISTFUNC<float> get_dist_func() { return fstdistfunc_; }

    void* get_dist_func_param() { return &dim_; }

    ~AngularDistanceSpace() {}
};

/* HammingDistanceFn - Calculate Hamming distance between 2 bit vectors.
 * Prototype is in HNSWLIB style */
float HammingDistanceFn(const void* __restrict pVect1,
                        const void* __restrict pVect2,
                        const void* __restrict qty_ptr) {
    size_t qty = *((const size_t*)qty_ptr);  /// dimension of the vector
    float dist = 0;
    unsigned long ldist = 0;
    const unsigned long* a = (const unsigned long*)pVect1;
    const unsigned long* b = (const unsigned long*)pVect2;

    /* Hamming Distance between 2 byte sequences - Number of bit positions
     * matching/different in both the sequences. In the plugin, we calculate
     * the diff'ing bit positions and that is the distance. Thus smaller
     * distance implies the vectors are 'nearer'/'similar' to each other.
     */
    size_t iter = (qty / (sizeof(unsigned long) * BITS_PER_BYTE));
    for (size_t i = 0; i < iter; i++) {
        unsigned long res = (*a ^ *b);
        a++;
        b++;

        ldist += __builtin_popcountll(res);
    }
    dist = ldist;
    return dist;
}

/* HammingBinaryVectorSpace : Implement hnswlib's SpaceInterface for
 * Hamming Distance based HNSW index for Binary Vectors.
 */
class HammingBinaryVectorSpace : public hnswlib::SpaceInterface<float> {
    hnswlib::DISTFUNC<float> fstdistfunc_;
    size_t data_size_;
    size_t dim_;

public:
    HammingBinaryVectorSpace(size_t dim) {
        fstdistfunc_ = HammingDistanceFn;
        dim_ = dim;
        data_size_ = (dim / BITS_PER_BYTE);  /// 1 bit per dimension - assumes
                                             /// dim is multiple of 8
    }

    size_t get_data_size() { return data_size_; }

    hnswlib::DISTFUNC<float> get_dist_func() { return fstdistfunc_; }

    void* get_dist_func_param() { return &dim_; }

    ~HammingBinaryVectorSpace() {}
};

/* onlineOption - the column's options ask for online (binlog) updates:
 * online=Y, in either case, as the plugin and component discovery accept it.
 * Shared by KNN and HNSW so an index agrees with its registration (#287). */
static bool onlineOption(MyVectorOptions& opts) {
    const string v = opts.getOption("online");
    return v == "Y" || v == "y";
}

/* KNNIndex - A vector index type that implements brute-force KNN search in
 * the MyVector plugin. This index type could possibly be faster than SQL
 * performing ORDER BY myvector_distance(...) [as long as all vectors fit
 * in memory].
 */
class KNNIndex : public AbstractVectorIndex {
public:
    KNNIndex(const string& name, const string& options);

    ~KNNIndex() {}

    /* Next 4 methods are no-op in the KNN in-memory index */
    bool saveIndex(const string& path, const string& option = "");

    bool saveIndexIncr(const string& path, const string& option = "");

    bool loadIndex(const string& path, bool requireSaved = false) override;

    bool dropIndex(const string& path, bool replaced = false);

    bool initIndex();

    bool closeIndex();

    string getName() { return m_name; }
    string getType() { return "KNN"; }

    bool isCosineMetric() const override {
        return (m_distfn == computeCosineDistance);
    }

    string getStatus();

    bool searchVectorNN(VectorPtr qvec,
                        int dim,
                        vector<KeyTypeInteger>& keys,
                        int n,
                        const unordered_set<KeyTypeInteger>* allowed = nullptr,
                        int ef_search = 0);
    bool insertVector(VectorPtr vec, int dim, KeyTypeInteger id);
    bool deleteVector(KeyTypeInteger id) override;

    /* Only with online=Y, as for HNSW and as docs/ONLINE_INDEX_UPDATES.md
     * says: a KNN index without it used to take every binlog update (#287). */
    bool supportsIncrUpdates() { return onlineOption(m_optionsMap); }

    bool supportsPersist() { return false; }

    bool supportsConcurrentUpdates() { return false; }  /// no mutexing!

    bool supportsIncrRefresh() { return true; }

    bool isReady() { return true; }

    std::string storageProblem() override {
        string st = MyVectorOptions(m_options).getOption("storage");
        if (!st.empty() && myvector_strcasecmp(st.c_str(), "file"))
            return "storage=" + st + " is for HNSW indexes; a KNN index is kept in memory only";
        return "";
    }

    bool isDirty() { return false; }  /// No persistence

    int getDimension() { return m_dim; }

    string getOptions() override { return m_options; }

    bool startParallelBuild(int nthreads) { return false; }

    void setUpdateTs(unsigned long ts) { m_updateTs = ts; }

    unsigned long getUpdateTs() { return m_updateTs; }

    unsigned long getRowCount() { return m_n_rows; }

    void getLastUpdateCoordinates(string& binlogFile, size_t& binlogPos) {
        std::lock_guard<std::mutex> l(m_coordMutex);
        binlogFile = m_binlogFile;
        binlogPos  = m_binlogPosition;
    }

    void setLastUpdateCoordinates(const string& binlogFile,
                                  const size_t& binlogPos) {
        std::lock_guard<std::mutex> l(m_coordMutex);
        m_binlogFile     = binlogFile;
        m_binlogPosition = binlogPos;
    }

private:
    string m_name;
    string m_options;
    int m_dim;
    unsigned long m_updateTs;
    MyVectorOptions m_optionsMap;

    /* Resolved (matched, canonical-case) distance metric name -- what the
     * index actually uses, as opposed to m_optionsMap.getOption("dist")
     * which is the raw, as-typed option value. getStatus() must report
     * this one; see issue #119 ("MYVECTOR_INDEX_STATUS prints the raw
     * option ... which hides the mismatch"). */
    string m_dist;

    /* Last binlog position applied. Until the index is built or loaded, it is
     * the "never" sentinel, so the binlog workers skip events for it: the index
     * is in the collection from open() on, before initIndex() runs (#187). */
    std::mutex m_coordMutex;
    string m_binlogFile = "zzzzzz.bin";
    size_t m_binlogPosition{99999999999};

    mutable std::shared_mutex search_insert_mutex_;

    atomic<unsigned long> m_n_rows{0};
    atomic<unsigned long> m_n_searches{0};

    /* The in-memory data store for the vectors */
    vector<pair<vector<FP32>, KeyTypeInteger>> m_vectors;

    double (*m_distfn)(const FP32* v1, const FP32* v2, int dim);
};

KNNIndex::KNNIndex(const string& name, const string& options)
    : m_name(name), m_options(options), m_optionsMap(options), m_updateTs(0) {
    m_dim = m_optionsMap.getIntOption("dim", 0);

    m_distfn = computeL2Distance;
    m_dist = "L2";
    string distOpt = m_optionsMap.getOption("dist");
    if (distOpt.size()) {
        if (!myvector_strcasecmp(distOpt.c_str(), "Cosine")) {
            m_distfn = computeCosineDistance;
            m_dist = "Cosine";
        } else if (!myvector_strcasecmp(distOpt.c_str(), "IP")) {
            m_distfn = computeIPDistance;
            m_dist = "IP";
        } else if (myvector_strcasecmp(distOpt.c_str(), "L2") &&
                   myvector_strcasecmp(distOpt.c_str(), "Euclidean"))
            /* Not an error that stops the index: a column comment written
             * before the MYVECTOR(...) DDL checked dist per type (#381), or
             * written by hand, keeps its index, with L2. */
            MYVEC_LOG_ERROR(
                "MyVector unknown dist option '%s' for index %s, using L2",
                distOpt.c_str(), name.c_str());
    } else {
        m_optionsMap.setOption("dist", "L2");
    }
    setUpdateTs(0);
}

/* Brute-force, exact search KNN implemented using in-memory vector<> and
 * priority queue. Potentially faster than SELECT ... ORDER BY
 * myvector_distance()
 */
bool KNNIndex::searchVectorNN(VectorPtr qvec,
                              int dim,
                              vector<KeyTypeInteger>& keys,
                              int n,
                              const unordered_set<KeyTypeInteger>* allowed,
                              int /* ef_search: exact search, not used */) {
    std::shared_lock lock(search_insert_mutex_);

    priority_queue<pair<FP32, KeyTypeInteger>> pq;
    keys.clear();

    /* Use priority queue to find out 'n' neighbours with least distance */
    for (auto& row : m_vectors) {
        if (allowed && !allowed->count(row.second))
            continue;
        vector<FP32>& a = row.first;
        double dist = m_distfn((FP32*)qvec, a.data(), m_dim);

        if (pq.size() < n)
            pq.push({dist, row.second});
        else {
            auto top = pq.top();
            if (dist < top.first) {
                pq.pop();
                pq.push({dist, row.second});
            }
        }
    } /* for */

    while (pq.size()) {
        auto r = pq.top();
        pq.pop();
        keys.push_back(r.second);
        (*tls_distances)[r.second] = r.first;  /// pkid -> distance
    }

    reverse(keys.begin(), keys.end());  /// nearest to farthest

    m_n_searches++;
    return true;
}

/* insertVector - just stash the vector into in-memory vector<> collection */
bool KNNIndex::insertVector(VectorPtr vec, int dim, KeyTypeInteger id) {
    std::unique_lock lock(search_insert_mutex_);

    FP32* fvec = static_cast<FP32*>(vec);
    vector<FP32> row(fvec, fvec + m_dim);
    m_vectors.push_back({row, id});  /// simple index - multithread safe

    m_n_rows++;

    return true;
}

/* deleteVector - drop every entry with this key (online DELETE/UPDATE) */
bool KNNIndex::deleteVector(KeyTypeInteger id) {
    std::unique_lock lock(search_insert_mutex_);
    size_t before = m_vectors.size();
    m_vectors.erase(std::remove_if(m_vectors.begin(), m_vectors.end(),
                                   [id](const pair<vector<FP32>, KeyTypeInteger>& e) {
                                       return e.second == id;
                                   }),
                    m_vectors.end());
    size_t removed = before - m_vectors.size();
    m_n_rows -= removed;
    return removed > 0;
}

bool KNNIndex::saveIndex(const string&, const string&) {
    MYVEC_LOG_WARN("KNN Memory Index (%s) - Save Index to disk is no-op",
                   m_name.c_str());

    return true;
}

bool KNNIndex::saveIndexIncr(const string&, const string&) {
    MYVEC_LOG_WARN("KNN Memory Index (%s) - Save Index Incr to disk is no-op",
                   m_name.c_str());

    return true;
}

bool KNNIndex::dropIndex(const string&, bool) {
    MYVEC_LOG_WARN("KNN Memory Index (%s) - Drop Index is no-op",
                   m_name.c_str());

    return true;
}

bool KNNIndex::loadIndex(const string&, bool) {
    MYVEC_LOG_WARN("KNN Memory Index (%s) - Load Index is no op",
                   m_name.c_str());
    return true;
}

bool KNNIndex::initIndex() {
    MYVEC_LOG_DEBUG("KNN Memory Index (%s) - initIndex()", m_name.c_str());

    /* A build clears the rows while searches may be iterating them: take the
     * same lock as insertVector()/deleteVector(). */
    std::unique_lock lock(search_insert_mutex_);
    m_vectors.clear();
    m_n_rows = 0;
    m_n_searches = 0;
    // Sentinel: any real binlog file name is lexicographically less than
    // "zzzzzz.bin", so isAfter() returns false until setLastUpdateCoordinates
    // is called with the BUILD position.
    setLastUpdateCoordinates("zzzzzz.bin", 99999999999);

    return true;
}

bool KNNIndex::closeIndex() { return true; }

string KNNIndex::getStatus() {
    std::stringstream ss;

    ss << endl;
    ss << "Vector Index : " << m_name << endl;
    ss << "Type : KNN" << endl;
    ss << "Dimension : " << m_dim << endl;
    ss << "Distance : " << m_dist << endl;
    ss << "Rows Inserted : " << m_n_rows << endl;
    ss << "Searches : " << m_n_searches << endl;

    return ss.str();
}

class HNSWMemoryIndex : public AbstractVectorIndex {
public:
    HNSWMemoryIndex(const string& name, const string& options);

    ~HNSWMemoryIndex();

    bool supportsIncrUpdates() { return m_incrUpdates; }
    bool supportsIncrRefresh() { return m_incrRefresh; }
    bool isDirty() { return m_isDirty; }

    bool saveIndex(const string& path, const string& option);

    bool saveIndexIncr(const string& path, const string& option);

    bool loadIndex(const string& path, bool requireSaved = false) override;

    bool dropIndex(const string& path, bool replaced = false);

    bool initIndex();

    bool closeIndex();

    string getName() { return m_name; }

    string getType() { return m_type; }

    bool isCosineMetric() const override {
        /* HNSW_BV always uses Hamming distance over dim/8 bytes, whatever
         * dist= says: callers that act on a cosine metric read the vector as
         * dim floats. */
        if (m_type == "HNSW_BV")
            return false;
        return (m_dist == "Cosine" || m_dist == "CosineNorm" || m_dist == "Angular");
    }

    string getStatus();

    /// false until the index is built or loaded, after a failed load (#265), and
    /// after an insert failed part-way through a graph change (#285)
    bool isReady() override {
        std::shared_lock<std::shared_mutex> g(m_graphLock);
        return graphUsable();
    }

    /// false only if the index file is missing (ENOENT); other errors are the
    /// load's to report
    bool hasSavedIndex(const string& path) override {
        string f = MyVectorIndexBase(path, m_name) + ".hnsw.index";
        bool files = access(f.c_str(), F_OK) == 0 || errno != ENOENT;
        if (isInnoDB() || m_declaredInnodb) {
            IndexStore* st = myvector_index_store();
            return files || st == nullptr || st->exists(m_name);
        }
        /* A refused load (files not written for the stored generation, 4.11)
         * is not "no saved index". */
        return files || !storageError().empty();
    }

    std::string storageProblem() override;
    std::string writeProblem(const char* action) override;
    bool isFollower() override { return m_follower; }
    std::string storedAt() override {
        /* A writer's checkpoint thread sets the position without this lock:
         * a checkpoint being written ends first. */
        std::unique_lock<std::shared_mutex> g(m_graphLock);
        finishCheckpointLocked();
        if (!graphUsable() || !m_innodb || !m_storedOnce)
            return "";
        return "generation " + std::to_string(m_storePos.generation) + ", checkpoint " +
               std::to_string(m_storePos.ckpt_seq);
    }
    void followStored(const IndexStore::Followed& row, const std::string& path,
                      int wait_timeout_sec) override;
    bool refreshBegan() override {
        std::unique_lock<std::shared_mutex> g(m_graphLock);
        if (m_follower)
            return false;
        m_buildsRunning++;
        return true;
    }
    void buildEnded() override {
        std::unique_lock<std::shared_mutex> g(m_graphLock);
        if (m_buildsRunning > 0)
            m_buildsRunning--;
    }
    bool followWantsComment(const IndexStore::Followed& row) override {
        if (!m_storageValid || row.format != 2)
            return false;
        /* file -> innodb: the writer's copy is active, this server still
         * holds the column as files. innodb -> file: the writer has moved
         * the index to its files, this server still holds the column as
         * InnoDB (any server: the one that writes the row may have taken the
         * index over since). */
        if (row.state == IndexStore::RowState::Active)
            return !m_declaredInnodb && !row.writer;
        return row.state == IndexStore::RowState::MigratingToFile && m_declaredInnodb;
    }
    bool noteStoredCopyKept(long long since_epoch) override {
        m_keptSince = since_epoch;
        if (since_epoch == 0 || !m_storageValid || m_declaredInnodb)
            return false;
        /* Still on InnoDB: to be moved to this server's files. Or nothing
         * loaded at all (its load failed): to be loaded, from its files or
         * the copy. */
        std::shared_lock<std::shared_mutex> g(m_graphLock);
        if (!graphUsable())
            return m_buildsRunning == 0 && !m_isParallelBuild;
        return m_innodb;
    }
    std::string storageError() override {
        std::lock_guard<std::mutex> l(m_storageErrorMutex);
        return m_storageError;
    }
    void setStorageError(const std::string& e) {
        std::lock_guard<std::mutex> l(m_storageErrorMutex);
        m_storageError = e;
    }

    /// The backend that holds the graph now: InnoDB tables (RFC-005) or files.
    /// It differs from what the column comment declares (m_declaredInnodb)
    /// only during a migration (4.11).
    bool isInnoDB() const { return m_innodb; }

    void noteComment(const std::string& options) override;
    std::string migrate(const std::string& target, const std::string& path) override;
    std::string migrateFinish(const std::string& target, const std::string& path) override;
    bool migrationWanted() override;
    void serveMigration(const MyVectorListenerPoint& at, const std::string& path) override;

    /// online=Y with storage=innodb: follows the binlog by GTID (Phase 1b)
    bool usesGtids() override { return m_incrUpdates && isInnoDB(); }
    bool setBaseGtids(const std::string& text) override;
    bool getBaseGtids(MyVectorGtidSet* out) override;
    void setBuiltGtids(const std::string& text) override;
    bool getBuiltGtids(MyVectorGtidSet* out) override;
    bool onlineInsert(const MyVectorGtid* gtid, VectorPtr vec, int dim,
                      KeyTypeInteger id) override;
    bool onlineDelete(const MyVectorGtid* gtid, KeyTypeInteger id) override;
    bool checkpointGtids(const MyVectorGtidSet& applied, bool own_only = false) override;
    void markStale(const std::string& why, const MyVectorGtidSet& observed) override;
    void finishCheckpoint() override;
    bool catchupWanted() override;
    bool catchupPoint(const MyVectorGtidSet* applied) override;

    bool searchVectorNN(VectorPtr qvec,
                        int dim,
                        vector<KeyTypeInteger>& keys,
                        int n,
                        const unordered_set<KeyTypeInteger>* allowed = nullptr,
                        int ef_search = 0);

    bool insertVector(VectorPtr vec, int dim, KeyTypeInteger id);
    bool deleteVector(KeyTypeInteger id) override;

    int getDimension() { return m_dim; }

    void setUpdateTs(unsigned long ts) { m_updateTs = ts; }

    unsigned long getUpdateTs() { return m_updateTs; }

    unsigned long getRowCount() { return m_n_rows; }

    string getOptions() override {
        std::lock_guard<std::mutex> l(m_optionsMutex);
        return m_options;
    }
    unsigned long getRejectedCount() override { return m_n_rejected; }

    bool startParallelBuild(int nthreads);

    virtual hnswlib::SpaceInterface<float>* getSpace(size_t dim);

    int getEfConstruction() { return m_ef_construction; }
    int getM() { return m_M; }
    int getSize() { return m_size; }

    void getLastUpdateCoordinates(string& binlogFile, size_t& binlogPos);
    void setLastUpdateCoordinates(const string& binlogFile,
                                  const size_t& binlogPos);
    void getCheckPointString(string& ckstr);

private:
    string m_name;
    string m_type;
    string m_options;
    MyVectorOptions m_optionsMap;
    unsigned long m_updateTs;

    int m_dim;
    int m_ef_construction;
    int m_ef_search;
    int m_M;
    int m_size;

    string m_dist;

    hnswlib::AlgorithmInterface<FP32>* m_alg_hnsw = nullptr;
    /* m_graphLock - guards m_alg_hnsw itself. Callers already hold the index's
     * shared lock (from get()/open()), which load and build can't upgrade, so
     * load/init/drop take this one exclusively while they replace or delete the
     * graph, and every method that uses the graph takes it shared: a search or
     * online update waits for the swap instead of using a deleted graph. Taken
     * only in the public methods below; the helpers they call (flushBatch*,
     * initGraph, getCheckPointString) don't take it again. */
    mutable std::shared_mutex m_graphLock;
    /// isReady() without the lock, for methods that already hold m_graphLock
    /// (taking a std::shared_mutex twice on one thread is undefined)
    bool graphUsable() const { return m_alg_hnsw != nullptr && !m_graphFailed; }
    bool initGraph();
    void dropGraph(const string& path);

public:
    /// drop and re-create under one exclusive lock: no "not loaded" gap
    bool rebuildIndex(const string& path) override;

private:
    hnswlib::SpaceInterface<float>* m_space = nullptr;

    atomic<unsigned long> m_n_rows{0};
    atomic<unsigned long> m_n_searches{0};
    /// rows hnswlib refused because the graph is full (size= reached, #285)
    atomic<unsigned long> m_n_rejected{0};
    /// an insert threw after the graph had started to change (not a capacity
    /// refusal): the graph may be inconsistent, so searches refuse it until it
    /// is rebuilt or reloaded (#285)
    atomic<bool> m_graphFailed{false};

    /// atomic: online workers and a checkpoint's writer thread both set it
    std::atomic<bool> m_isDirty{false};
    string m_storage;       ///< the storage= option as first given, for messages
    bool m_storageValid{true};             ///< it was "file" or "innodb"
    std::atomic<bool> m_innodb{false};          ///< the backend in use
    std::atomic<bool> m_declaredInnodb{false};  ///< the backend the comment names
    std::mutex m_optionsMutex;  ///< m_options and m_comment change at a migration's end
    string m_comment;           ///< the column comment last seen (noteComment)
    string m_storageError;  ///< last storage failure, for the caller's message
    std::mutex m_storageErrorMutex;  ///< saves run under the shared graph lock
    bool m_storedOnce{false};  ///< a storage=innodb save or load succeeded
    bool saveToStore();
    bool saveToStoreAs(const std::string& gtids, bool from_file = false);
    /* A load from InnoDB in two steps: the read needs no lock (it fills a new
     * graph object from what never changes in this one: name, type, metric,
     * dimension), so a follower's reload leaves searches alone until the new
     * graph is put in place, under m_graphLock held exclusively. */
    struct StoreRead {
        hnswlib::SpaceInterface<float>* space = nullptr;
        hnswlib::HierarchicalDiskNSW<FP32>* fresh = nullptr;
        unsigned long long stored_ts = 0;
        std::string err, gtids;
        IndexStore::Position pos;
        IndexStore::LoadStatus status = IndexStore::LoadStatus::Unavailable;
        void discard() {
            delete fresh;
            delete space;
            fresh = nullptr;
            space = nullptr;
        }
    };
    void readFromStore(StoreRead* r);
    bool installFromStore(StoreRead* r, bool requireSaved);
    bool loadFromStore(bool requireSaved);

    /* ---- replicated mode (RFC-005 4.10) ----
     * m_follower: another server writes this index's rows; this one loads
     * what replication brings (followStored(), once a second) and never
     * writes them. An online index also applies, in memory, the row changes
     * of its own binlog that the checkpoint does not include (catch-up,
     * below). Set with the graph, under m_graphLock held exclusively.
     * m_graphEpoch changes with every graph put in place or freed, so that
     * work prepared without the lock is dropped if the graph changed
     * meanwhile. */
    std::atomic<bool> m_follower{false};
    /* Writer: a transaction that changed something other than the stored
     * indexes was read since the last checkpoint taken (checkpointGtids()). */
    std::atomic<bool> m_userChangePending{true};
    /* Follower: the graph is not a checkpoint of its writer (it was this
     * server's own until the role changed), so the next thing to do is a
     * load of the whole index, never an apply. Under m_graphLock. */
    bool m_followWhole{false};
    std::string m_writerUuid;
    /* This server writes the index's row, which is 'migrating_to_file' since
     * then (seconds since 1970; 0: it is not). For getStatus(). */
    std::atomic<long long> m_keptSince{0};
    /* Builds between rebuildIndex() and buildEnded(), and refreshes between
     * refreshBegan() and buildEnded(): the graph is theirs to add rows to,
     * and nothing loads another in its place. Under m_graphLock. */
    int m_buildsRunning{0};
    unsigned long long m_graphEpoch{nextGraphEpoch()};
    /* One counter for every index object: an epoch read from one object is
     * never the epoch of the object that replaced it under the same name
     * (a build with changed options does that). */
    static unsigned long long nextGraphEpoch() {
        static std::atomic<unsigned long long> next{0};
        return ++next;
    }
    /// the follower thread's own state; m_followMutex for what getStatus() reads
    std::mutex m_followMutex;
    std::string m_followError;
    std::string m_followLogged;  ///< the last message logged, to log each once
    bool m_followShort{false};   ///< a checkpoint's rows have not all arrived
    bool m_followShortReported{false};
    std::chrono::steady_clock::time_point m_followShortSince, m_followRetryAt;
    void followProblem(const std::string& what);
    bool followReload(unsigned long long epoch, const std::string* adopt_path = nullptr);

    /* ---- catch-up in memory on a follower (RFC-005 4.10, Phase 2c) ----
     * A follower's online index has its base set too: the transactions of
     * the checkpoint its graph was loaded from or brought to. The binlog
     * workers apply the row changes of every other transaction to the graph
     * in memory, as they do on the writer, so searches here see what
     * replication has brought since that checkpoint. Nothing of it is
     * stored. The next checkpoint puts the writer's graph back: it replaces
     * every chunk the writer changed and every chunk changed here (the
     * graph's dirty lists name them) and drops the nodes added here
     * (m_followNodes is where they start).
     *
     * The listener has read past transactions that the new checkpoint does
     * not include, and their changes are gone with the old graph, so each
     * new base set asks the listener to start its stream again from a point
     * all of whose earlier transactions are in the set (m_catchupPending,
     * catchupPoint()). An index that does not ask has applied everything the
     * listener read: its base set takes those transactions in, and it skips
     * them when they come by again.
     *
     * While a checkpoint is read to be applied the base set is unknown
     * (m_catchupPaused), so that the dirty lists stay as they were read:
     * what the workers skip meanwhile comes by again after the restart.
     * m_catchupOff: why nothing is applied, for MYVECTOR_INDEX_STATUS.
     * The three under m_gtidMutex; m_followNodes under m_graphLock. */
    size_t m_followNodes{0};
    bool m_catchupPending{false};
    bool m_catchupPaused{false};
    std::string m_catchupOff;
    std::string m_catchupLogged;  ///< the reason last logged (listener thread only)
    bool followPause(IndexStore::Delta* local, unsigned long long epoch);
    /// the graph is a checkpoint with these transactions (m_graphLock exclusive)
    void catchupFrom(const std::string& gtids);
    void catchupStop(const std::string& why);
    bool followExport(const IndexStore::Followed& row, const std::string& path,
                      unsigned long long epoch, std::string* why);
    /* innodb -> file for an online index on a follower (4.11, fifth part):
     * the follower thread asks (the generation and checkpoint of the row
     * that is kept), and the binlog listener writes the files at a point
     * where the graph holds exactly the row changes before its position
     * (serveMigration()). Under m_migMutex. */
    unsigned long long m_exportGen{0};  ///< 0: not asked for
    unsigned long long m_exportSeq{0};
    /// the generation of the dropped row a follower's graph was last
    /// unloaded for (kUnload in followStored()); under m_graphLock
    unsigned long long m_unloadGen{0};
    std::chrono::steady_clock::time_point m_exportNext;
    std::string m_exportWaiting;  ///< why not yet, for MYVECTOR_INDEX_STATUS
    void followExportOnline(const MyVectorListenerPoint& at, const std::string& path);
    bool loadFromFiles(const string& path, bool requireSaved);

    /* ---- moving between files and InnoDB (RFC-005 4.11) ----
     * An online index changes backend only where its graph is known exactly:
     * the binlog listener is between two transactions with nothing queued and
     * calls serveMigration(). m_mig is what was asked for; a caller of
     * migrate() waits on m_migCv, a load that found the index on the other
     * backend just leaves the request (finish: also remove the old copy). */
    struct Migration {
        bool wanted = false, to_innodb = false, finish = false;
        bool running = false, done = false;
        unsigned attempt = 0;   ///< counts the listener's attempts at it
        /// its caller gave up while an attempt ran: dropped if that attempt
        /// ends without moving the index
        bool abandoned = false;
        /// a request left by a load is tried again after a failure, not sooner
        std::chrono::steady_clock::time_point next_try;
        std::string error;      ///< of the last attempt; "" if none or it worked
        std::string waiting;    ///< why it has not happened yet
        /// The answer for the callers of migrate() waiting on this request.
        /// Each keeps its own reference, so a later request can't hand them
        /// its result.
        struct Outcome {
            bool done = false;
            std::string error;
        };
        std::shared_ptr<Outcome> outcome;
    };
    std::mutex m_migMutex;
    std::condition_variable m_migCv;
    Migration m_mig;
    /// saved into InnoDB as 'migrating_from_file': no checkpoints until
    /// migrateFinish() makes the row active
    std::atomic<bool> m_awaitActive{false};
    /// An online index was loaded from its files while the binlog listener was
    /// past their checkpoint: row changes in between never reached the graph,
    /// so it must not be stored as holding every transaction before the
    /// listener's position (m_graphLock)
    bool m_fileGap = false;
    enum class Switch { kDone, kLater, kFailed };
    Switch switchBackend(bool to_innodb, const MyVectorListenerPoint* at,
                         const std::string& path, std::string* why);
    std::string finishSwitch(bool to_innodb, const std::string& path);
    void cancelMigration();
    void removeFiles(const string& path);
    bool insertVectorLocked(VectorPtr vec, int dim, KeyTypeInteger id);
    bool deleteVectorLocked(KeyTypeInteger id);
    IndexStore::GraphSource storeSource(hnswlib::HierarchicalDiskNSW<FP32>* disk);

    /* ---- online + storage=innodb (RFC-005 Phase 1b) ----
     * m_baseGtids: the transactions the graph includes, as of its build, load
     * or last checkpoint; row changes of other transactions are applied on top.
     * Unknown (m_baseKnown false) until the index is built or loaded: binlog
     * workers then skip it, as file-backed indexes do with the "never"
     * coordinates below. Both change only under m_graphLock held exclusively
     * (load, build start) or under m_writeGate held exclusively (checkpoint,
     * build end), and are read under m_graphLock shared + m_gtidMutex. */
    std::mutex m_gtidMutex;
    MyVectorGtidSet m_baseGtids;
    bool m_baseKnown{false};
    /* An index that is not usesGtids(): the executed set at its last build or
     * refresh, or the one stored with it in InnoDB (#333). Under m_gtidMutex. */
    MyVectorGtidSet m_builtGtids;
    bool m_builtKnown{false};
    std::string builtGtidsText();
    bool skipsGtid(const MyVectorGtid* gtid);
    /* m_writeGate - online row changes hold it shared, a save or checkpoint
     * into InnoDB exclusively, so the rows written are one state of the graph.
     * Taken after m_graphLock (shared), never before. */
    std::shared_mutex m_writeGate;
    IndexStore::Position m_storePos;  ///< the stored state the graph extends
    bool m_storeCleanup{true};   ///< a checkpoint may have left unpublished rows
    bool m_needFullSave{false};  ///< the graph was rebuilt and is not stored yet
    std::string m_lastCkptError;  ///< logged once, not at every interval

    /* ---- checkpoints written off the listener thread (RFC-005 4.4, D12) ----
     * checkpointGtids() copies what changed under m_writeGate and hands the
     * copy to m_ckptThread, which writes it while online updates continue.
     * While m_ckptInFlight is set the thread owns m_storePos, m_storeCleanup
     * and m_lastCkptError, and nobody else touches them: the listener skips
     * the index, and everything that replaces the graph or its stored
     * generation calls finishCheckpointLocked() first. The thread takes
     * neither m_graphLock nor m_writeGate, so waiting for it under them
     * cannot deadlock. */
    struct CheckpointSnapshot {
        IndexStore::GraphSource src;  ///< header, counts, gtids; closures read the maps
        IndexStore::Delta delta;
        std::map<size_t, std::string> vectors, links, upper;  ///< by first node / node
        std::set<hnswlib::tableint> full, level0, uppers;     ///< taken dirty sets
        MyVectorGtidSet next;
        size_t bytes = 0;
        long long paused_ms = 0;
    };
    std::thread m_ckptThread;
    std::atomic<bool> m_ckptInFlight{false};
    void writeCheckpoint(std::shared_ptr<CheckpointSnapshot> snap,
                         hnswlib::HierarchicalDiskNSW<FP32>* disk);
    void logCheckpoint(const IndexStore::Position& pos, const IndexStore::Delta& delta,
                       long long total_ms, long long paused_ms);
    void giveBackCheckpoint(const CheckpointSnapshot& snap,
                            hnswlib::HierarchicalDiskNSW<FP32>* disk) noexcept;
    void checkpointFailed(const std::string& err);
    void checkpointWorks();
    /* Wait for a checkpoint being written. Call with m_graphLock held
     * exclusively, or shared with m_writeGate exclusive: that is also what
     * serializes the join. */
    void finishCheckpointLocked() {
        if (m_ckptThread.joinable())
            m_ckptThread.join();
    }

    bool m_incrUpdates;
    bool m_incrRefresh;

    /* Temporary store for multi-threaded, parallel index build */
    vector<char> m_batch;
    vector<KeyTypeInteger> m_batchkeys;
    /// atomic: the listener's checkpoint reads it while a build sets it
    std::atomic<bool> m_isParallelBuild{false};

    bool flushBatchParallel();
    bool flushBatchSerial();
    bool addPointChecked(const void* data, KeyTypeInteger id);

    int m_threads;

    /// last update coordinates. Until the index is built or loaded they are the
    /// "never" sentinel, so the binlog workers skip it: open() puts the index in
    /// the collection before initIndex() creates m_alg_hnsw (#187).
    std::mutex m_coordMutex;
    string m_binlogFile = "zzzzzz.bin";
    size_t m_binlogPosition = 99999999999;
};

HNSWMemoryIndex::HNSWMemoryIndex(const string& name, const string& options)
    : m_name(name), m_options(options), m_optionsMap(options), m_updateTs(0) {
    bool valid = true;
    m_dim = m_optionsMap.getIntOption("dim", 0, &valid);
    m_size = m_optionsMap.getIntOption("size", 0, &valid);
    m_ef_construction = m_optionsMap.getIntOption("ef", 100, &valid);
    m_ef_search = m_ef_construction;
    m_M = m_optionsMap.getIntOption("M", 16, &valid);
    m_type = m_optionsMap.getOption("type");  // Supports HNSW and HNSW_BV
    /* getSpace() matches the type exactly. VectorIndexCollection::open() accepts it
     * in any case, so a lower-case "hnsw" used to reach here unmatched, getSpace()
     * returned nullptr and the first use of the null space crashed mysqld. */
    transform(m_type.begin(), m_type.end(), m_type.begin(), [](unsigned char c) {
        return static_cast<char>(toupper(c));
    });
    m_incrUpdates = onlineOption(m_optionsMap);  /// Y or y, as discovery accepts
    m_incrRefresh = m_optionsMap.getOption("track").length() > 0;
    m_storage = m_optionsMap.getOption("storage");
    transform(m_storage.begin(), m_storage.end(), m_storage.begin(),
              [](unsigned char c) { return static_cast<char>(tolower(c)); });
    if (m_storage.empty())
        m_storage = "file";
    m_storageValid = (m_storage == "file" || m_storage == "innodb");
    m_declaredInnodb = (m_storage == "innodb");
    m_innodb = m_declaredInnodb.load();
    m_comment = options;

    m_dist = "L2";

    {
        string distOpt = m_optionsMap.getOption("dist");
        if (!myvector_strcasecmp(distOpt.c_str(), "Cosine"))
            m_dist = "Cosine";
        else if (!myvector_strcasecmp(distOpt.c_str(), "CosineNorm"))
            m_dist = "CosineNorm";
        else if (!myvector_strcasecmp(distOpt.c_str(), "Angular"))
            m_dist = "Angular";
        else if (m_type == "HNSW_BV" &&
                 !myvector_strcasecmp(distOpt.c_str(), "Hamming"))
            ; /* what an HNSW_BV index uses whatever dist= says: see getSpace() */
        else if (distOpt.size() && myvector_strcasecmp(distOpt.c_str(), "L2") &&
                 myvector_strcasecmp(distOpt.c_str(), "Euclidean"))
            /* Not an error that stops the index: a column created before
             * the MYVECTOR(...) DDL checked dist per type (#381), e.g.
             * type=HNSW,dist=IP, keeps its index, with L2. */
            MYVEC_LOG_ERROR(
                "MyVector unknown dist option '%s' for index %s, using L2",
                distOpt.c_str(), name.c_str());
    }

    if (m_optionsMap.getOption("ef_search").length())
        m_ef_search = m_optionsMap.getIntOption("ef_search", m_ef_construction);

    MYVEC_LOG_DEBUG("hnsw index params %s %s  %d %d %d %d %d",
                name.c_str(),
                m_type.c_str(),
                m_dim,
                m_size,
                m_ef_construction,
                m_ef_search,
                m_M);
}

HNSWMemoryIndex::~HNSWMemoryIndex() {
    finishCheckpointLocked();  // the writer thread uses the graph's dirty lists
    if (m_alg_hnsw)
        delete m_alg_hnsw;
    if (m_space)
        delete m_space;
}

bool HNSWMemoryIndex::initIndex() {
    std::unique_lock<std::shared_mutex> g(m_graphLock);
    return initGraph();
}

/* initGraph - create an empty graph. m_graphLock held exclusively. */
bool HNSWMemoryIndex::initGraph() {
    MYVEC_LOG_DEBUG("hnsw initIndexO %p %s %d %d %d %d %d",
                this,
                m_name.c_str(),
                m_dim,
                m_size,
                m_ef_construction,
                m_ef_search,
                m_M);
    m_space = getSpace(m_dim);

    m_alg_hnsw = new hnswlib::HierarchicalDiskNSW<FP32>(
        m_space, m_size, m_M, m_ef_construction);

    (dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw))
        ->setEf(m_ef_search);

    m_n_rows = 0;
    m_n_searches = 0;
    m_n_rejected = 0;
    m_graphFailed = false;

    setLastUpdateCoordinates("zzzzzz.bin", 99999999999);
    setUpdateTs(0);
    {
        /* An empty graph includes no known set of transactions until a build
         * says so: binlog workers skip it meanwhile. */
        std::lock_guard<std::mutex> l(m_gtidMutex);
        m_baseGtids.clear();
        m_baseKnown = false;
        m_catchupPending = m_catchupPaused = false;
        m_catchupOff.clear();
        m_builtGtids.clear();
        m_builtKnown = false;
    }
    m_storePos = IndexStore::Position();
    m_needFullSave = false;
    m_follower = false;
    m_followNodes = 0;
    m_graphEpoch = nextGraphEpoch();

    return true;
}

void HNSWMemoryIndex::getCheckPointString(string& ckstr) {
    stringstream ss;

    if (supportsIncrUpdates()) {
        string binlogFile;
        size_t binlogPos = 0;

        getLastUpdateCoordinates(binlogFile, binlogPos);
        ss << "Checkpoint:binlog:" << binlogFile << ":" << binlogPos;
    } else {
        /* The position of the last build or refresh, so an index reloaded
         * from these files still knows it (#333). Before the timestamp, which
         * stays the text after the last ':' as earlier versions read it. Left
         * out if there is none, or if the name could push the status record
         * past its 256 bytes. */
        string binlogFile;
        size_t binlogPos = 0;

        getLastUpdateCoordinates(binlogFile, binlogPos);
        if (!binlogFile.empty() && binlogFile != "zzzzzz.bin" &&
            binlogFile.length() <= 100 &&
            binlogFile.find_first_of(",;=|") == string::npos)
            ss << "Built:binlog:" << binlogFile << ":" << binlogPos << ";";
        ss << "Checkpoint:timestamp:" << getUpdateTs();
    }
    ckstr = ss.str();
}

bool HNSWMemoryIndex::saveIndex(const string& path, const string& option) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
#ifdef TODO
    if (!m_isDirty) {
        MYVEC_LOG_WARN("HNSW index %s is not updated, save not required",
                       m_name.c_str());
        return true;
    }
#endif

    // lockExclusive();

    if (m_isParallelBuild) {
        flushBatchSerial();  // last batch, maybe small
        // The pending batch is now in the in-memory graph; this is a distinct,
        // already-completed step from the on-disk write below, so it must not be
        // repeated on a later call just because that write happens to fail.
        m_isParallelBuild = false;
    }

    /* A graph an insert left inconsistent must never reach disk: a later load
     * would make it searchable again (#285 review). Checked after the flush
     * above, which can fail too. */
    if (m_graphFailed) {
        MYVEC_LOG_ERROR("Index %s: not saving it, an insert failed part-way;"
                        " rebuild it with MYVECTOR_INDEX_BUILD.",
                        m_name.c_str());
        return false;
    }

    if (isInnoDB())
        return saveToStore();

    MYVEC_LOG_DEBUG(
        "HNSWemoryIndex::saveIndex %s %s.", path.c_str(), option.c_str());

    string filename = MyVectorIndexBase(path, m_name) + ".hnsw.index";

    string checkPointStr;
    getCheckPointString(checkPointStr);

    if (!m_alg_hnsw) {
        MYVEC_LOG_ERROR("HNSWMemoryIndex::saveIndex (%s) : null HNSW object.",
                    m_name.c_str());
        return false;
    }

    hnswlib::HierarchicalDiskNSW<FP32>* alg_hnsw =
        dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
    alg_hnsw->setCheckPointId(checkPointStr);

    /* RFC-005 4.11: files written whole on this server carry the generation
     * of the index's row in myvector.index_meta, if it has one; a load uses
     * files next to a dropped row only with that marker. The row itself stops
     * counting once the files are complete (below). */
    IndexStore* st = myvector_index_store();
    IndexStore::Info row;
    if (option == "build" && st != nullptr) {
        std::string ierr;
        if (!st->info(m_name, &row, &ierr)) {
            /* Files without the marker next to a stored copy would lose to
             * that copy at the next load. */
            setStorageError("could not check myvector.index_meta for a stored copy (" +
                            ierr + "); nothing was saved");
            MYVEC_LOG_ERROR("Index %s: %s.", m_name.c_str(), storageError().c_str());
            return false;
        }
        const std::string gen =
            row.state == IndexStore::RowState::None ? "" : std::to_string(row.generation);
        if (alg_hnsw->getExportGen() != gen)  // a checkpoint may be reading it
            alg_hnsw->setExportGen(gen);
    }

    /* hnswlib reports I/O errors (unwritable directory, disk full, ...) by throwing
     * std::runtime_error. Letting one escape into mysqld aborts the whole server
     * (std::terminate), so turn it into a failed save that the caller can report. */
    try {
        if (option == "build") {
            // hnswlib method for full write/rewrite. Expect 10GB to take 10 secs.
            alg_hnsw->saveIndex(filename);
        } else {
            // "refresh" or "checkpoint" - special MyVector incremental persistence.
            alg_hnsw->doCheckPoint(filename);
        }
    } catch (const std::exception& e) {
        MYVEC_LOG_ERROR("HNSWMemoryIndex::saveIndex (%s) failed writing %s: %s",
                        m_name.c_str(),
                        filename.c_str(),
                        e.what());
        return false;
    }

    m_isDirty = false;

    /* A file-backed index was built while a stored copy exists (the comment
     * was changed to storage=file and the index rebuilt instead of migrated):
     * the files are the index now, so a later load must not prefer the rows. */
    /* Replicated mode: not a row another server writes (this server builds
     * its own file index next to it; the files carry the row's generation,
     * so they are still the index when the row is dropped), and not a row
     * that is kept for the followers of a move to files (4.11). */
    const bool rowStays =
        st != nullptr && st->replicated() && row.format == 2 &&
        (!row.writer || row.state == IndexStore::RowState::MigratingToFile);
    if (option == "build" && st != nullptr && row.state != IndexStore::RowState::None &&
        row.state != IndexStore::RowState::Dropped && !rowStays) {
        std::string derr;
        if (!st->drop(m_name, &derr)) {
            /* The files carry the row's generation, so a load uses them and
             * retires the row; say that it is still there. */
            setStorageError("its files are saved, but the stored copy in InnoDB could "
                            "not be removed (" + derr + "); MYVECTOR_INDEX_LOAD tries "
                            "again");
            MYVEC_LOG_ERROR("Index %s: %s.", m_name.c_str(), storageError().c_str());
            return false;
        }
    }

    return true;
}

bool HNSWMemoryIndex::saveIndexIncr(const string& path, const string& option) {
    return true;
}

static GtidListenerState myvector_gtid_listener_state(MyVectorGtidSet* seen);
static bool myvector_has_export(const std::string& path, const std::string& name,
                                unsigned long long generation);
static std::string myvector_sync_index_dir(const std::string& path, const std::string& name);
static long long myvector_migration_retain();

/* loadIndex - RFC-005 4.11: the column comment says which backend the index
 * should be on (m_declaredInnodb), the index_meta row and the files say where
 * a complete copy is. Load that copy; if it is on the other backend, move it:
 * at once for an index that is not online, at the binlog listener's next safe
 * point for an online one (it follows the binlog as the copy's backend does
 * until then). */
bool HNSWMemoryIndex::loadIndex(const string& path, bool requireSaved) {
    std::unique_lock<std::shared_mutex> g(m_graphLock);  // replaces the graph
    finishCheckpointLocked();  // the load reads what a checkpoint may be publishing
    setStorageError("");
    const bool declared = m_declaredInnodb;
    /* Replicated mode (RFC-005 4.10, 4.11) has one move between backends:
     * file -> innodb, made by the server that writes the index rows. Every
     * other server only reads: it keeps the files it has until the writer's
     * copy is active. A file-backed index has nothing else to do with the
     * tables there. */
    const bool replicated =
        myvector_index_store() != nullptr && myvector_index_store()->replicated();
    IndexStore* st = myvector_index_store();
    IndexStore::Info row;
    bool rowKnown = false;
    if (st != nullptr && m_storageValid) {
        std::string ierr;
        rowKnown = st->info(m_name, &row, &ierr);
        if (!rowKnown && !declared && !replicated)
            MYVEC_LOG_WARN("Index %s: could not read myvector.index_meta (%s); loading "
                           "its files as they are.",
                           m_name.c_str(), ierr.c_str());
    }
    using RS = IndexStore::RowState;
    /* This server's own unfinished move to InnoDB, in replicated mode. */
    const bool ownMove = replicated && rowKnown && row.format == 2 && row.writer &&
                         row.state == RS::MigratingFromFile;
    /* And its own move to files, which it finishes (a server that took the
     * index over before it had exported, or lost its files). */
    const bool ownToFile = replicated && rowKnown && row.format == 2 && row.writer &&
                           row.state == RS::MigratingToFile;
    const bool moves = !replicated || ownMove || ownToFile;
    /* A build of this index is adding rows to the graph here (it began
     * while the column still named files, or before the writer's rows
     * arrived): another server's copy is not loaded under it. The follower
     * thread loads it when the build has ended. */
    if (m_buildsRunning > 0 && replicated && declared &&
        (!rowKnown || (row.format == 2 && !row.writer))) {  // not read: not loaded either
        setStorageError("a build of this index is running on this server; its writer's "
                        "copy is loaded when the build has ended");
        return false;
    }

    /* The graph in memory is on the other backend than the column names (a
     * move that stopped part-way, or a comment that changed): it is at least
     * as new as either saved copy, so move it instead of reading one of them.
     * For an online index a reload would also lose what the binlog listener
     * applied since that copy was saved. */
    /* (Not a graph this server followed: that is another server's checkpoint,
     * and the row names this server now. It is read as the writer's first.) */
    if (graphUsable() && m_innodb != declared && !m_isParallelBuild && moves &&
        !m_follower) {
        if (m_incrUpdates) {
            std::lock_guard<std::mutex> l(m_migMutex);
            if (!(m_mig.wanted && m_mig.to_innodb == declared)) {
                m_mig = Migration();
                m_mig.wanted = true;
                m_mig.to_innodb = declared;
                m_mig.waiting = "waiting for the binlog listener";
            }
            m_mig.finish = true;
            return true;
        }
        cancelMigration();
        std::string why;
        if (switchBackend(declared, nullptr, path, &why) != Switch::kDone ||
            !(why = finishSwitch(declared, path)).empty()) {
            setStorageError("it could not be moved to storage=" +
                            std::string(declared ? "innodb" : "file") + ": " + why);
            MYVEC_LOG_ERROR("Index %s: %s. The index in memory is unchanged.",
                            m_name.c_str(), storageError().c_str());
            return false;
        }
        return true;
    }

    /* A load decides anew where the index is, and what was asked of the old
     * graph is void once it is replaced; a failed load that keeps the graph
     * in memory keeps its backend and its pending move too. */
    const bool wasInnodb = m_innodb, wasAwait = m_awaitActive;
    auto failed = [&]() {
        if (m_alg_hnsw != nullptr) {
            m_innodb = wasInnodb;
            m_awaitActive = wasAwait;
        } else {
            m_innodb = m_declaredInnodb.load();
            cancelMigration();
        }
        return false;
    };

    const string indexfile = MyVectorIndexBase(path, m_name) + ".hnsw.index";
    const bool files = access(indexfile.c_str(), F_OK) == 0;
    bool fromStore = declared;
    bool markFiles = false;   // files of a migration that never changed the comment
    bool needMarker = false;  // files next to a dropped row
    bool retireRow = false;   // an active row next to its own complete export
    bool adopted = false;     // replicated mode: a taken-over move's stored copy
    bool toFileRow = false;   // replicated mode: its own export next to an active row
    /* Replicated mode: a copy another state of the row says is there. If it
     * is not after all (the row changed since it was read), nothing is
     * loaded: an online index does not start empty in its place. */
    bool keptCopy = false;
    if (rowKnown) {
        if (declared) {
            if (row.state == RS::MigratingFromFile || row.state == RS::None)
                fromStore = !files;
        } else if (replicated) {
            /* The files are the index. Only this server's own move that
             * stopped before the comment changed is taken back (below). */
            markFiles = ownMove;
            /* No files, and the row is this server's with a complete copy:
             * it took the index over from the server that was moving it (or
             * loaded that copy before, and the comment was never changed).
             * That copy is the index; MYVECTOR_INDEX_MIGRATE names it in the
             * comment. */
            if (!files && row.format == 2 && row.writer &&
                (row.state == RS::MigratingFromFile || row.state == RS::Active)) {
                fromStore = true;
                adopted = true;
            }
            /* innodb -> file (4.11). This server uses files only if it wrote
             * them for the row's generation. */
            const bool ownFiles = files && row.format == 2 &&
                                  myvector_has_export(path, m_name, row.generation);
            if (row.format == 2 && row.state == RS::Active && !row.writer && !ownFiles) {
                /* Its writer's copy is the index (the column says files only
                 * since a moment: the comment of a move to files comes
                 * before the row's change). Files that are here were not
                 * written for this generation. Read and followed. */
                fromStore = true;
                keptCopy = true;
            } else if (row.format == 2 && row.state == RS::MigratingToFile) {
                /* The stored copy is complete and kept for this: without
                 * files of its own a server reads it, and then writes its
                 * files (the writer below, a follower in followStored()). */
                fromStore = !ownFiles;
                keptCopy = fromStore;
            } else if (row.format == 2 && row.state == RS::Dropped && !row.never_active) {
                /* The stored copy was the index, and is gone: only files this
                 * server wrote for that generation stand in for it (an
                 * export, or a build of its own since). */
                needMarker = true;
            } else if (row.format == 2 && row.state == RS::Active && row.writer && ownFiles) {
                /* Its move stopped after the column comment changed. */
                toFileRow = true;
            }
        } else {
            fromStore = (row.state == RS::Active);
            /* innodb -> file stopped after the comment changed: the export
             * carries the row's generation and has been the index since
             * (its checkpoints went to the files), so the rows are the older
             * copy. Without such files the rows are exported again. */
            std::string marker;
            if (fromStore && files &&
                hnswlib::HierarchicalDiskNSW<FP32>::readExportGen(indexfile, &marker) &&
                marker == std::to_string(row.generation)) {
                fromStore = false;
                retireRow = true;
            }
            markFiles = (row.state == RS::MigratingFromFile);
            needMarker = (row.state == RS::Dropped || row.state == RS::MigratingToFile);
        }
    }
    if (replicated && needMarker && !files && !fromStore && !graphUsable()) {
        /* Nothing to load, and an online index must not start empty here as
         * one that was never built does: it was built, and its only copy
         * for this server is gone. */
        setStorageError("its copy in InnoDB was removed (the index was moved to files on "
                        "its writer, or dropped) and this server has no files of it. "
                        "Build it here with MYVECTOR_INDEX_BUILD");
        MYVEC_LOG_ERROR("Index %s: not loaded, %s.", m_name.c_str(), storageError().c_str());
        return failed();
    }
    /* Replicated mode: only the writer ends a move. Another server has no
     * index until then (the load below finds nothing active). */
    if ((declared || adopted) && fromStore && rowKnown &&
        row.state == RS::MigratingFromFile && (!replicated || ownMove)) {
        /* The files are gone: the stored copy is the only one, and complete. */
        std::string aerr;
        if (!st->activate(m_name, row.generation, &aerr)) {
            setStorageError(aerr);
            return false;
        }
    }

    /* As above, for a column that says files: a build here is filling the
     * graph, and the copy another state of the row says is there (a kept
     * one, a writer's) must not replace it under the build. */
    if (fromStore && m_buildsRunning > 0 && replicated && !declared) {
        setStorageError("a build of this index is running on this server; the copy in "
                        "InnoDB is loaded when the build has ended");
        return failed();
    }

    m_innodb = fromStore;
    if (fromStore) {
        /* An active row was stored: if its copy is gone by now (dropped
         * since the row was read), that is an error, not an index that
         * starts empty; and the files below stay. */
        if (!loadFromStore(requireSaved || keptCopy ||
                           (rowKnown && row.state == RS::Active)))
            return failed();
        m_fileGap = false;
        /* Files next to an active row the column names are what an
         * innodb -> file move left before the comment changed, or older:
         * never the index (4.11). Gone, they can't be mistaken for an export
         * of this generation later. The same for a server that follows an
         * active row while its column still says files (the row of a move
         * to InnoDB can get here before the comment does): its files are
         * not of this generation, and it would not come back to remove
         * them once it follows. */
        if ((declared || keptCopy) && rowKnown && row.state == RS::Active && files &&
            graphUsable())
            removeFiles(path);
    } else if (!loadFromFiles(path, requireSaved)) {
        /* The export could not be loaded after all: the rows it was made
         * from are still the index. So is the copy that is kept after a
         * move to files (4.11), which this server then writes out again. */
        const bool kept = replicated && rowKnown && !declared && row.format == 2 &&
                          row.state == RS::MigratingToFile && m_buildsRunning == 0;
        if (!retireRow && !kept)
            return failed();
        MYVEC_LOG_WARN("Index %s: its files could not be loaded; loading the copy in "
                       "InnoDB they were exported from.",
                       m_name.c_str());
        retireRow = false;
        fromStore = true;
        keptCopy = kept;
        m_innodb = true;
        if (!loadFromStore(requireSaved || kept))
            return failed();
        m_fileGap = false;
    } else {
        auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
        if (needMarker && files &&
            (disk == nullptr || disk->getExportGen() != std::to_string(row.generation))) {
            /* Files left by an earlier migration, or copied from elsewhere:
             * never a stand-in for the index that was stored (4.11). */
            delete m_alg_hnsw;
            delete m_space;
            m_alg_hnsw = nullptr;
            m_space = nullptr;
            setStorageError("its files were not written for the index's current "
                            "generation (" + std::to_string(row.generation) + ")");
            MYVEC_LOG_ERROR("Index %s: not loaded, %s. Rebuild it with "
                            "MYVECTOR_INDEX_BUILD.",
                            m_name.c_str(), storageError().c_str());
            return failed();
        }
        if (markFiles && files && disk != nullptr) {
            /* A file -> innodb migration stopped before the comment changed:
             * the files stay the index. Mark them for the row's generation,
             * then retire the row. */
            string ck;
            getCheckPointString(ck);
            std::string derr;
            try {
                disk->setExportGen(std::to_string(row.generation));
                disk->writeExportGen(indexfile, ck);
                if (!st->drop(m_name, &derr))
                    MYVEC_LOG_WARN("Index %s: the copy an unfinished migration left in "
                                   "InnoDB was not removed (%s).",
                                   m_name.c_str(), derr.c_str());
            } catch (const std::exception& e) {
                MYVEC_LOG_WARN("Index %s: could not mark its files after an unfinished "
                               "migration (%s).",
                               m_name.c_str(), e.what());
            }
        }
        if (toFileRow && graphUsable()) {
            /* What finishSwitch() does, which this move did not get to. */
            std::string berr = myvector_sync_index_dir(path, m_name);
            if (berr.empty()) {
                if (myvector_migration_retain() > 0)
                    st->beginToFile(m_name, row.generation, &berr);
                else
                    st->drop(m_name, &berr);
            }
            if (!berr.empty())
                MYVEC_LOG_WARN("Index %s: loaded from its files; its move to files is "
                               "not finished (%s). MYVECTOR_INDEX_MIGRATE tries again.",
                               m_name.c_str(), berr.c_str());
        }
        /* Also for a row already dropped: deleting its chunks may have failed
         * when it was, and nothing else would try again. Replicated mode:
         * only the server that writes the row. */
        if (retireRow || (needMarker && row.state == RS::Dropped && files &&
                          !(replicated && row.format == 2 && !row.writer))) {
            std::string derr;
            if (!st->drop(m_name, &derr))
                MYVEC_LOG_WARN("Index %s: loaded from its files; the older copy in "
                               "InnoDB was not removed (%s). The next load tries again.",
                               m_name.c_str(), derr.c_str());
        }
    }
    cancelMigration();
    m_awaitActive = false;
    if (m_innodb == declared || !graphUsable())
        return true;
    if (adopted) {
        MYVEC_LOG_INFO("Index %s: this server has no files of it; loaded the copy a move "
                       "to InnoDB left (generation %llu). Call MYVECTOR_INDEX_MIGRATE to "
                       "name it in the column comment.",
                       m_name.c_str(), m_storePos.generation);
        return true;
    }
    if (!moves) {
        if (fromStore && rowKnown && row.state == RS::MigratingToFile)
            MYVEC_LOG_INFO("Index %s: loaded from the copy its writer keeps in InnoDB after "
                           "moving the index to files.",
                           m_name.c_str());
        else if (fromStore)
            MYVEC_LOG_INFO("Index %s: this server has no files of it; loaded its writer's "
                           "copy in InnoDB, though its column says storage=file here.",
                           m_name.c_str());
        else if (rowKnown && row.format == 2 && !row.writer &&
            (row.state == RS::MigratingFromFile || row.state == RS::Active))
            MYVEC_LOG_INFO("Index %s: loaded from its files; its writer is moving it to "
                           "InnoDB, and this server follows that copy once it is "
                           "complete.",
                           m_name.c_str());
        else
            MYVEC_LOG_WARN("Index %s: loaded from its files, but its column says "
                           "storage=innodb. It stays on its files until it is moved "
                           "(MYVECTOR_INDEX_MIGRATE) or built again on the primary "
                           "(myvector_index_replication is ON).",
                           m_name.c_str());
        return true;
    }

    /* The copy is on the other backend: move it to the declared one. */
    MYVEC_LOG_INFO("Index %s: loaded from %s, but its column says storage=%s; moving it.",
                   m_name.c_str(), fromStore ? "InnoDB" : "its files",
                   declared ? "innodb" : "file");
    if (m_incrUpdates) {
        std::lock_guard<std::mutex> l(m_migMutex);
        m_mig = Migration();
        m_mig.wanted = true;
        m_mig.to_innodb = declared;
        m_mig.finish = true;
        m_mig.waiting = "waiting for the binlog listener";
        return true;
    }
    std::string why;
    if (switchBackend(declared, nullptr, path, &why) != Switch::kDone ||
        !(why = finishSwitch(declared, path)).empty()) {
        std::lock_guard<std::mutex> l(m_migMutex);
        m_mig.to_innodb = declared;
        m_mig.error = why;
        MYVEC_LOG_ERROR("Index %s: could not be moved to storage=%s (%s); it stays "
                        "loaded from %s. MYVECTOR_INDEX_MIGRATE tries again.",
                        m_name.c_str(), declared ? "innodb" : "file", why.c_str(),
                        fromStore ? "InnoDB" : "its files");
    }
    return true;
}

/* loadFromFiles - the file loader. m_graphLock held exclusively. */
bool HNSWMemoryIndex::loadFromFiles(const string& path, bool requireSaved) {
    string indexfile = MyVectorIndexBase(path, m_name) + ".hnsw.index";

    /* Checked before the current graph is freed, under the same lock:
     * - ENOENT with requireSaved (an explicit MYVECTOR_INDEX_LOAD): fail and
     *   keep the graph in memory as it is.
     * - ENOENT otherwise (startup): no saved files is not an error; the index
     *   starts empty (an online index that was never built, for example).
     * - EACCES, EIO etc. on files that may exist, and files that exist but
     *   can't be loaded, are a failed load: the index is left with no graph,
     *   so searches fail with an error instead of silently returning nothing,
     *   and the caller reports it (#265). */
    int access_errno = 0;
    if (access(indexfile.c_str(), F_OK) != 0) {
        access_errno = errno;
        if (access_errno == ENOENT && requireSaved) {
            MYVEC_LOG_ERROR("No saved HNSW index for %s (%s); keeping the index"
                            " in memory as it is.",
                            m_name.c_str(), indexfile.c_str());
            return false;
        }
    }

    if (m_alg_hnsw)
        delete m_alg_hnsw;
    if (m_space)
        delete m_space;

    m_alg_hnsw = nullptr;
    m_space = nullptr;
    m_fileGap = false;
    m_follower = false;
    m_graphEpoch = nextGraphEpoch();

    if (access_errno == ENOENT) {  // initGraph() allocates its own space
        MYVEC_LOG_INFO("No saved HNSW index for %s (%s); starting empty.",
                       m_name.c_str(), indexfile.c_str());
        return initGraph();
    }
    if (access_errno != 0) {
        MYVEC_LOG_ERROR("Cannot access HNSW index file for %s (%s): %s",
                        m_name.c_str(), indexfile.c_str(),
                        strerror(access_errno));
        return false;
    }

    m_space = getSpace(m_dim);

    MYVEC_LOG_DEBUG(
        "Loading HNSW index %s from %s", m_name.c_str(), indexfile.c_str());

    /* hnswlib's own validation throws std::runtime_error, but a corrupted
     * max_elements_ (still only bounded against 0 and against overflow of
     * its product with size_data_per_element_, never given a sane upper
     * ceiling) can also drive std::vector<std::mutex>(max_elements) etc. to
     * throw std::bad_alloc or std::length_error -- neither derives from
     * std::runtime_error, so neither was caught here, letting a single
     * crafted file's header abort the entire server via std::terminate()
     * (review of audit run-1, Slice 4: PR #235). Catch any std::exception. */
    m_alg_hnsw = nullptr;
    m_n_rejected = 0;  /// counts refusals of this graph only (#285)
    m_graphFailed = false;
    try {
        m_alg_hnsw = new hnswlib::HierarchicalDiskNSW<FP32>(m_space, indexfile);
    } catch (const std::exception& e) {
        MYVEC_LOG_ERROR("Error loading hnsw index (%s) from file %s : %s",
                        m_name.c_str(),
                        indexfile.c_str(),
                        e.what());
    }

    if (!m_alg_hnsw) {
        return false;
    } else {
        /* The loader leaves hnswlib's default search effort (ef = 10). Apply
         * the index's own, as initGraph() does for a new graph: without this a
         * loaded index searched with ef 10 whatever its ef / ef_search option
         * said, until it was rebuilt (#291). */
        dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw)
            ->setEf(m_ef_search);

        string binlogFile;
        size_t binlogPosition = 0;
        size_t ts = 0;

        string ckid =
            dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw)
                ->getCheckPointId();

        if (ckid.find("Checkpoint:timestamp") != string::npos) {
            ts = atol(ckid.substr(ckid.rfind(":") + 1).c_str());
            MYVEC_LOG_DEBUG("load index checkpoint ts = %lu.", ts);
            setUpdateTs(ts);
            /* Built:binlog:<file>:<pos>;Checkpoint:timestamp:<ts> (#333) */
            static const string kBuilt = "Built:binlog:";
            size_t b = ckid.find(kBuilt);
            size_t e = (b == string::npos) ? string::npos : ckid.find(';', b);
            if (e != string::npos) {
                string built = ckid.substr(b + kBuilt.length(), e - (b + kBuilt.length()));
                size_t c = built.rfind(':');
                if (c != string::npos && c > 0 && c + 1 < built.length() &&
                    built.find_first_not_of("0123456789", c + 1) == string::npos)
                    setLastUpdateCoordinates(built.substr(0, c),
                                             strtoull(built.c_str() + c + 1, nullptr, 10));
            }
        } else if (ckid.find("Checkpoint:binlog") != string::npos) {
            // ckptid=Checkpoint:binlog:binlog.000516:6761
            size_t p1 = ckid.rfind(":");
            binlogPosition = atol(ckid.substr(p1 + 1).c_str());
            size_t p2 = ckid.rfind(":", p1 - 1);
            binlogFile = ckid.substr(p2 + 1, (p1 - (p2 + 1)));
            setLastUpdateCoordinates(binlogFile, binlogPosition);
        }
        /* The listener replays from the oldest checkpoint only for the
         * indexes it loads when it starts. On any other thread, while it is
         * reading the binlog, it may be past this checkpoint already. */
        MyVectorGtidSet seen;
        m_fileGap = m_incrUpdates &&
                    myvector_gtid_listener_state(&seen) != GtidListenerState::kNotRunning;
    }

    MYVEC_LOG_DEBUG(
        "debug HNSW index %s from %s", m_name.c_str(), indexfile.c_str());
    dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw)->debug();
    return true;
}

bool HNSWMemoryIndex::dropIndex(const string& path, bool replaced) {
    std::unique_lock<std::shared_mutex> g(m_graphLock);  // deletes the graph
    finishCheckpointLocked();
    cancelMigration();
    dropGraph(path);
    /* A build's rebuildIndex() keeps the stored generation until the new
     * one is published; only a drop removes it (RFC-005 4.6, 4.11). A drop
     * also removes the copy a migration left on the other backend: the files
     * above, and here the rows of an index whose comment says storage=file. */
    IndexStore* st = myvector_index_store();
    /* A follower's rows are its writer's to drop (RFC-005 4.10): an explicit
     * MYVECTOR_INDEX_DROP was refused before it got here, and a table dropped
     * by replication is dropped on the writer too. */
    if (m_follower) {
        /* Unless the rows name this server since: it took the index over,
         * and its listener has not started again yet. */
        IndexStore::Info own;
        std::string oerr;
        if (st == nullptr)
            return true;
        if (!st->info(m_name, &own, &oerr)) {
            setStorageError("its graph was removed here, but myvector.index_meta could "
                            "not be read to see which server writes its stored copy (" +
                            oerr + ")");
            MYVEC_LOG_ERROR("Index %s: %s", m_name.c_str(), storageError().c_str());
            return false;
        }
        if (own.format != 2 || !own.writer)
            return true;
    }
    bool stored = isInnoDB() || m_declaredInnodb;
    if (st != nullptr && (!stored || st->replicated())) {
        IndexStore::Info row;
        std::string ierr;
        if (!st->info(m_name, &row, &ierr)) {
            setStorageError("its files were deleted, but myvector.index_meta could not "
                            "be checked for a stored copy (" + ierr + ")");
            MYVEC_LOG_ERROR("Index %s: %s", m_name.c_str(), storageError().c_str());
            return false;
        }
        if (!st->replicated()) {
            /* A dropped row too: its chunks may still be waiting to be deleted. */
            stored = row.state != IndexStore::RowState::None;
        } else if (row.format == 2 && !row.writer) {
            /* Another server's rows (this server built its own file index
             * next to them, or has not loaded them): that server's to drop. */
            return true;
        } else if (replaced && row.format == 2 &&
                   row.state == IndexStore::RowState::MigratingToFile) {
            /* The copy this server keeps for the replicas after a move to
             * files, and the index is only opened again to be built from
             * other options: the replicas still read it. Whatever backend
             * the old object was on (it may be the follower's of a moment
             * ago, on InnoDB, in a takeover). */
            return true;
        } else if (!stored) {
            /* A file index of this server's whose stored copy it still
             * keeps for the replicas (4.11): a drop ends that too, or a
             * later load would bring the index back from the copy. A
             * dropped row too: its chunks may still be waiting to be
             * deleted. Not when the index is only opened again to be built
             * from other options: the replicas still read the copy. */
            stored = !replaced && row.format == 2 &&
                     row.state != IndexStore::RowState::None;
        }
    }
    if (stored) {
        std::string err;
        if (st == nullptr) {
            setStorageError("storage=innodb needs the MyVector component: the index's "
                            "stored rows were not deleted");
            MYVEC_LOG_ERROR("Index %s: %s", m_name.c_str(), storageError().c_str());
            return false;
        }
        if (!st->drop(m_name, &err)) {
            MYVEC_LOG_ERROR("Index %s: dropping its stored rows failed: %s",
                            m_name.c_str(), err.c_str());
            setStorageError(err);
            return false;
        }
    }
    return true;
}

bool HNSWMemoryIndex::rebuildIndex(const string& path) {
    std::unique_lock<std::shared_mutex> g(m_graphLock);
    finishCheckpointLocked();
    /* A build makes the index anew on the backend its column names. */
    cancelMigration();
    m_awaitActive = false;
    m_fileGap = false;
    m_innodb = m_declaredInnodb.load();
    if (!m_innodb && m_follower) {
        /* The graph was another server's stored copy, and the column says
         * files (4.11): what is built is this server's own. */
        m_follower = false;
        m_followWhole = false;
        m_storedOnce = false;
        m_storePos = IndexStore::Position();
    }
    dropGraph(path);
    /* A new graph must be saved even if no row is added to it (an emptied
     * table): with storage=innodb an unchanged-looking index skips its save. */
    m_isDirty = true;
    bool ok = initGraph();
    m_needFullSave = true;  // whatever is stored is the previous graph
    m_buildsRunning++;  // until buildEnded()
    return ok;
}

/* dropGraph - delete the saved files and free the graph. m_graphLock held
 * exclusively. */
void HNSWMemoryIndex::dropGraph(const string& path) {
    const string base = MyVectorIndexBase(path, m_name);
    string indexfile = base + ".hnsw.index";
    myvector_unlink(indexfile.c_str());
    string linksfile = base + ".hnsw.index.links";
    myvector_unlink(linksfile.c_str());
    string linksdatafile = base + ".hnsw.index.links.data";
    myvector_unlink(linksdatafile.c_str());
    string statusfile = base + ".hnsw.index.status";
    myvector_unlink(statusfile.c_str());
    string ckptfile = base + ".hnsw.index.ckpt.state";
    myvector_unlink(ckptfile.c_str());

    if (m_alg_hnsw)
        delete m_alg_hnsw;
    m_alg_hnsw = nullptr;
    m_graphEpoch = nextGraphEpoch();

    if (m_space)
        delete m_space;
    m_space = nullptr;
}

bool HNSWMemoryIndex::closeIndex() { return true; }

hnswlib::SpaceInterface<float>* HNSWMemoryIndex::getSpace(size_t dim) {
    if (m_type == "HNSW" && m_dist == "L2")
        return new hnswlib::L2Space(m_dim);
    else if (m_type == "HNSW" && m_dist == "CosineNorm")
        return new hnswlib::InnerProductSpace(m_dim);
    else if (m_type == "HNSW" && m_dist == "Cosine")
        return new AngularDistanceSpace(m_dim);
    else if (m_type == "HNSW" && m_dist == "Angular")
        return new AngularDistanceSpace(m_dim);
    else if (m_type == "HNSW_BV")
        return new HammingBinaryVectorSpace(m_dim);

    return nullptr;
}

/* ---- storage=innodb (RFC-005 Phase 1a) ---- */

static IndexStore* g_index_store = nullptr;
IndexStore* myvector_index_store() { return g_index_store; }
void myvector_set_index_store(IndexStore* store) { g_index_store = store; }

/* RFC-005 D12: the most a checkpoint may copy so that it can be written while
 * online updates continue (myvector_checkpoint_buffer_bytes in myvector.cnf). */
static std::atomic<size_t> g_checkpoint_buffer_bytes{kDefaultCheckpointBufferBytes};
void myvector_set_checkpoint_buffer_bytes(size_t bytes) { g_checkpoint_buffer_bytes = bytes; }
static std::atomic<long long> g_migration_retain_seconds{86400};
void myvector_set_migration_retain_seconds(long long seconds) {
    g_migration_retain_seconds = seconds < 0 ? 0 : seconds;
}
static long long myvector_migration_retain() { return g_migration_retain_seconds.load(); }
/* This server has files of the index that it wrote for that generation of
 * its stored row (RFC-005 4.11). */
static bool myvector_has_export(const std::string& path, const std::string& name,
                                unsigned long long generation) {
    const std::string file = MyVectorIndexBase(path, name) + ".hnsw.index";
    std::string marker;
    /* All of them: the marker alone is not an index that can be loaded. */
    return access(file.c_str(), R_OK) == 0 && access((file + ".links").c_str(), R_OK) == 0 &&
           access((file + ".links.data").c_str(), R_OK) == 0 &&
           hnswlib::HierarchicalDiskNSW<FP32>::readExportGen(file, &marker) &&
           marker == std::to_string(generation);
}

/* A new file's name is durable only once its directory is. "" or why not. */
static std::string myvector_sync_index_dir(const std::string& path, const std::string& name) {
#ifndef _WIN32
    const std::string file = MyVectorIndexBase(path, name) + ".hnsw.index";
    const size_t slash = file.rfind('/');
    const std::string dir = slash == std::string::npos ? "." : file.substr(0, slash + 1);
    int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd < 0 || fsync(dfd) != 0) {
        const std::string err =
            "could not sync the index directory (" + std::string(strerror(errno)) + ")";
        if (dfd >= 0)
            close(dfd);
        return err;
    }
    close(dfd);
#endif
    return "";
}

/* Until when a copy that is kept since `since` (seconds since 1970) stays. */
static std::string myvector_kept_until(long long since) {
    time_t until = (time_t)(since + g_migration_retain_seconds.load());
    struct tm tm_buf;
    char text[40] = "";
#ifdef _WIN32
    gmtime_s(&tm_buf, &until);
#else
    gmtime_r(&until, &tm_buf);
#endif
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S UTC", &tm_buf);
    return text;
}

/* Why this server follows no index now ("" if it does, or has none to
 * follow): what IndexStore::followerProblem() said at the last check. */
static std::mutex g_follow_problem_mutex;
static std::string g_follow_problem;
static std::string myvector_follow_problem() {
    std::lock_guard<std::mutex> l(g_follow_problem_mutex);
    return g_follow_problem;
}

/* The binlog listener, as far as loads need it (Phase 1b). */
static std::atomic<GtidListenerFn> g_gtid_listener{nullptr};
void myvector_set_gtid_listener(GtidListenerFn fn) { g_gtid_listener = fn; }
static std::atomic<ListenerConnIdsFn> g_listener_conn_ids{nullptr};
void myvector_set_listener_conn_ids(ListenerConnIdsFn fn) { g_listener_conn_ids = fn; }
static std::atomic<ListenerOffFn> g_listener_off{nullptr};
void myvector_set_listener_off(ListenerOffFn fn) { g_listener_off = fn; }
static GtidListenerState myvector_gtid_listener_state(MyVectorGtidSet* seen) {
    GtidListenerFn fn = g_gtid_listener.load();
    return fn ? fn(seen) : GtidListenerState::kNotRunning;
}

std::string HNSWMemoryIndex::storageProblem() {
    if (!m_storageValid)
        return "unknown storage '" + m_storage + "' (use storage=file or storage=innodb)";
    if (!m_declaredInnodb && !isInnoDB())
        return "";
    IndexStore* st = myvector_index_store();
    if (st == nullptr)
        return "storage=innodb needs the MyVector component (INSTALL COMPONENT), not the "
               "plugin";
    /* A build with track= reads only the rows its tracking column selects,
     * while an online index stored in InnoDB records every transaction up to
     * the build as included: a row the filter left out would never arrive. */
    if (m_incrUpdates && m_incrRefresh)
        return "online=Y can't be combined with track= for storage=innodb; use one of them";
    return st->checkServer();
}

IndexStore::GraphSource HNSWMemoryIndex::storeSource(
    hnswlib::HierarchicalDiskNSW<FP32>* disk) {
    IndexStore::GraphSource src;
    src.header = disk->headerBytes();
    src.node_count = disk->getCurrentElementCount();
    src.vector_record = disk->vectorRecordBytes();
    src.link_record = disk->linkRecordBytes();
    src.metric = (m_type == "HNSW_BV" ? "Hamming" : m_dist);
    src.dim = m_dim;
    src.update_ts = getUpdateTs();
    src.vectors = [disk](size_t first, size_t count) {
        return disk->exportVectorChunk(first, count);
    };
    src.links = [disk](size_t first, size_t count) {
        return disk->exportLinkChunk(first, count);
    };
    src.upper = [disk](size_t node) { return disk->upperLinksBytes(node); };
    return src;
}

/* saveToStore - publish the graph as a new generation. m_graphLock held shared;
 * the parallel-build flush and the #285 check in saveIndex() have run. */
bool HNSWMemoryIndex::saveToStore() {
    setStorageError("");
    if (myvector_index_store() == nullptr || m_alg_hnsw == nullptr) {
        std::string why = myvector_index_store() == nullptr
                              ? "storage=innodb needs the MyVector component"
                              : "the index has no graph to save";
        setStorageError(why);
        MYVEC_LOG_ERROR("Index %s: %s", m_name.c_str(), why.c_str());
        return false;
    }
    if (m_follower)
        return true;  // its rows are its writer's; there is nothing of its own to save
    if (usesGtids()) {
        /* An online index is saved whole once, by its build; after that the
         * binlog listener checkpoints what changes, at points where it knows
         * which transactions the graph includes. A whole save from here is
         * needed only while the build's own save has not succeeded. */
        std::unique_lock<std::shared_mutex> gate(m_writeGate);
        finishCheckpointLocked();  // a whole save replaces what it is writing into
        if (m_storedOnce && !m_needFullSave)
            return true;
        std::string gtids;
        {
            std::lock_guard<std::mutex> l(m_gtidMutex);
            if (!m_baseKnown) {
                setStorageError("the index has not been built: nothing to save");
                return false;
            }
            gtids = m_baseGtids.toString();
        }
        return saveToStoreAs(gtids);
    }
    /* The component's build saves twice (inside BuildMyVectorIndexSQL and
     * after it); with no change in between, the second would only write the
     * same generation again. */
    if (m_storedOnce && !m_isDirty)
        return true;
    return saveToStoreAs(builtGtidsText());
}

/* How many groups of `size` consecutive node ids the sorted ids fall in. */
static size_t myvector_count_groups(const std::vector<size_t>& sorted_ids, size_t size) {
    size_t groups = 0, last = (size_t)-1;
    for (size_t id : sorted_ids) {
        if (id / size != last) {
            last = id / size;
            groups++;
        }
    }
    return groups;
}

/* saveToStoreAs - write the whole graph as a new generation that includes the
 * transactions in gtids. For an online index m_writeGate is held exclusively. */
bool HNSWMemoryIndex::saveToStoreAs(const std::string& gtids, bool from_file) {
    IndexStore* st = myvector_index_store();
    auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
    IndexStore::GraphSource src = storeSource(disk);
    src.gtids = gtids;
    std::string err;
    IndexStore::Position pos;
    auto started = std::chrono::steady_clock::now();
    if (!st->save(m_name, src, &pos, &err, from_file)) {
        setStorageError(err);
        MYVEC_LOG_ERROR("Index %s: saving to InnoDB failed: %s", m_name.c_str(),
                        err.c_str());
        return false;
    }
    MYVEC_LOG_INFO("Index %s: saved to InnoDB as generation %llu in %lld ms: %zu vector "
                   "chunks, %zu link chunks, %zu upper rows, %zu bytes. Nodes: %zu.",
                   m_name.c_str(), pos.generation,
                   (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - started).count(),
                   pos.vector_chunks, pos.link_chunks, pos.upper_rows, pos.bytes,
                   (size_t)src.node_count);
    m_isDirty = false;
    m_storedOnce = true;
    m_storePos = pos;
    m_storeCleanup = false;  // a save leaves nothing unpublished in its generation
    m_needFullSave = false;
    if (usesGtids())
        disk->clearFlushList();  // everything is stored: the next checkpoint's delta starts here
    return true;
}

/* loadFromStore - read the stored graph into a new graph object, and only on
 * success put it in place of the current one. m_graphLock held exclusively.
 * Same outcomes as the file loader (RFC-005 Phase 0): no saved index with
 * requireSaved keeps the current graph; without it starts empty; invalid
 * stored data leaves the index with no graph. Storage that can't be read at all
 * keeps the current graph. */
bool HNSWMemoryIndex::loadFromStore(bool requireSaved) {
    setStorageError("");
    if (myvector_index_store() == nullptr) {
        setStorageError("storage=innodb needs the MyVector component");
        return false;
    }
    StoreRead r;
    readFromStore(&r);
    return installFromStore(&r, requireSaved);
}

/* readFromStore - read the stored graph into a new graph object. Takes no
 * lock: see StoreRead. */
void HNSWMemoryIndex::readFromStore(StoreRead* r) {
    IndexStore* st = myvector_index_store();
    if (st == nullptr) {
        r->err = "storage=innodb needs the MyVector component";
        return;
    }
    hnswlib::SpaceInterface<float>* space = r->space = getSpace(m_dim);
    auto* fresh = r->fresh = new hnswlib::HierarchicalDiskNSW<FP32>(space);
    IndexStore::GraphSink sink;
    sink.begin = [&](const std::string& header, size_t count, unsigned long long ts) {
        fresh->beginImport(space, header, count, 0);
        r->stored_ts = ts;
    };
    sink.vectors = [&](size_t first, const std::string& d) {
        fresh->importVectorChunk(first, d);
    };
    sink.links = [&](size_t first, const std::string& d) {
        fresh->importLinkChunk(first, d);
    };
    sink.end_level0 = [&]() { fresh->endLevel0Import(); };
    sink.upper = [&](size_t node, const std::string& d) { fresh->importUpper(node, d); };
    sink.finish = [&]() { fresh->finishImport(); };
    r->status = st->load(m_name, (m_type == "HNSW_BV" ? "Hamming" : m_dist), m_dim, sink,
                         &r->pos, &r->gtids, &r->err);
}

/* installFromStore - put what readFromStore() read in place of the current
 * graph, or dispose of it. m_graphLock held exclusively. */
bool HNSWMemoryIndex::installFromStore(StoreRead* r, bool requireSaved) {
    IndexStore::LoadStatus status = r->status;
    std::string& err = r->err;
    const IndexStore::Position& pos = r->pos;
    MyVectorGtidSet base;
    bool refused = false;  // the stored index is sound but can't be used now
    if (status == IndexStore::LoadStatus::Refused)
        refused = true;  // stored in the other mode (4.10): err says which
    /* A follower's load does not depend on what the listener has read: see
     * catchupFrom() below. */
    if (status == IndexStore::LoadStatus::Ok && usesGtids() && !pos.follower) {
        /* The stored graph includes the transactions in gtids; the listener
         * applies the others from the binlog. That only works if it has not
         * already read past one of them: a row change it read while this index
         * was not loaded is gone (RFC-005 4.10). */
        MyVectorGtidSet seen;
        GtidListenerState ls = myvector_gtid_listener_state(&seen);
        if (!base.parse(r->gtids)) {
            status = IndexStore::LoadStatus::Failed;
            err = "the stored index has an unreadable GTID set";
        } else if (ls == GtidListenerState::kStarting) {
            refused = true;
            err = "the binlog listener is starting; load the index again in a moment";
        } else if (ls == GtidListenerState::kUnknown) {
            refused = true;
            err = "the binlog listener does not know which transactions precede its "
                  "position (see the server log)";
        } else if (ls == GtidListenerState::kStreaming && !base.containsAll(seen)) {
            refused = true;
            err = "its checkpoint is older than the binlog listener's position; later "
                  "changes can't be applied to it";
        }
    }
    /* What was read is another server's copy, and a build of this index is
     * adding rows to the graph here: it is not put in the build's place,
     * whatever the row looked like when the load began. Both under the
     * exclusive graph lock, as is the count. */
    if (status == IndexStore::LoadStatus::Ok && pos.follower && m_buildsRunning > 0) {
        refused = true;
        err = "a build of this index is running on this server; its writer's copy is "
              "loaded when the build has ended";
    }
    if (refused) {
        /* Nothing is wrong with the stored rows or with the graph in memory
         * (which, if there is one, is newer than they are): keep both. */
        r->discard();
        setStorageError(err);
        MYVEC_LOG_ERROR("Index %s: not loaded from InnoDB (the index in memory is "
                        "unchanged): %s",
                        m_name.c_str(), err.c_str());
        return false;
    }
    if (status == IndexStore::LoadStatus::Ok) {
        delete m_alg_hnsw;
        delete m_space;
        m_alg_hnsw = r->fresh;
        m_space = r->space;
        r->fresh->setEf(m_ef_search);  // as initGraph() does: the ef_search option
        m_graphFailed = false;
        m_n_rows = r->fresh->getCurrentElementCount() - r->fresh->getDeletedCount();
        m_followNodes = r->fresh->getCurrentElementCount();
        r->fresh = nullptr;
        r->space = nullptr;
        setUpdateTs(r->stored_ts);  // the refresh watermark saved with this graph
        m_isDirty = false;
        m_storedOnce = true;
        m_storePos = pos;
        m_storeCleanup = true;  // an earlier process may have died mid-checkpoint
        m_needFullSave = false;
        m_follower = pos.follower;
        m_followWhole = false;
        m_writerUuid = pos.writer_uuid;
        m_graphEpoch = nextGraphEpoch();
        {
            std::lock_guard<std::mutex> l(m_gtidMutex);
            m_baseGtids = base;
            m_baseKnown = usesGtids() && !pos.follower;
            m_catchupPending = m_catchupPaused = false;
            m_catchupOff.clear();
            /* An index that does not follow the binlog by GTID was stored
             * with the executed set of its build (#333); "" before that. */
            m_builtKnown = !usesGtids() && !r->gtids.empty() &&
                           m_builtGtids.parse(r->gtids) && !m_builtGtids.empty();
            if (!m_builtKnown)
                m_builtGtids.clear();
        }
        /* A follower applies the row changes after this checkpoint from its
         * own binlog (catch-up, 4.10). Where the listener is does not matter
         * to the load: it starts its stream again for this base set. */
        if (pos.follower)
            catchupFrom(r->gtids);
        /* The stored set is this graph's; a position left in memory by an
         * earlier build of this index here is another graph's, and the DROP
         * check would go by it first. */
        if (!usesGtids() && !r->gtids.empty()) {
            MyVectorGtidSet stored;
            if (getBuiltGtids(&stored))
                setLastUpdateCoordinates("zzzzzz.bin", 99999999999);
        }
        return true;
    }
    r->discard();
    if (status == IndexStore::LoadStatus::NotSaved) {
        if (requireSaved) {
            MYVEC_LOG_ERROR("No saved index for %s in InnoDB; keeping the index in memory"
                            " as it is.",
                            m_name.c_str());
            return false;
        }
        delete m_alg_hnsw;
        delete m_space;
        m_alg_hnsw = nullptr;
        m_space = nullptr;
        return initGraph();
    }
    if (status == IndexStore::LoadStatus::Unavailable) {
        /* The stored index could not be read; that says nothing about it, so
         * the graph in memory (if any) stays. */
        setStorageError("storage could not be read, the index in memory is unchanged: " +
                        err);
        MYVEC_LOG_ERROR("Index %s: %s", m_name.c_str(), storageError().c_str());
        return false;
    }
    setStorageError(err);
    MYVEC_LOG_ERROR("Error loading hnsw index (%s) from InnoDB: %s", m_name.c_str(),
                    err.c_str());
    delete m_alg_hnsw;
    delete m_space;
    m_alg_hnsw = nullptr;
    m_space = nullptr;
    m_graphEpoch = nextGraphEpoch();
    return false;
}

static bool myvector_parse_storage(const std::string& text, bool* innodb);

std::string myvector_online_warning(const char* vecid, const char* options) {
    ListenerOffFn fn = g_listener_off.load();
    std::string why, brief;
    if (!fn || !fn(&why, &brief))
        return "";
    MyVectorOptions vo(options ? options : "");
    if (!onlineOption(vo))
        return "";
    MYVEC_LOG_WARN("Index %s is online=Y, but online index updates are off: %s. Row "
                   "changes do not reach the index. Restart the server (or reinstall "
                   "the component), then build the index again.",
                   vecid, why.c_str());
    /* A SIGNAL carries 128 characters. */
    return "Online index updates are off (" + brief +
           "): restart the server, then build this online=Y index again.";
}

std::string myvector_replica_warning(const char* vecid, const char* options) {
    IndexStore* st = myvector_index_store();
    if (st == nullptr || st->replicated())
        return "";
    MyVectorOptions vo(options ? options : "");
    bool innodb = false;
    if (!myvector_parse_storage(vo.getOption("storage"), &innodb) || !innodb)
        return "";
    std::vector<unsigned long> own;
    ListenerConnIdsFn fn = g_listener_conn_ids.load();
    if (fn)
        fn(&own);
    long long n = 0;
    std::string err;
    if (!st->replicasConnected(own, &n, &err)) {
        MYVEC_LOG_WARN("Index %s: whether replicas are connected could not be checked "
                       "(%s).",
                       vecid, err.c_str());
        return "";
    }
    if (n == 0)
        return "";
    MYVEC_LOG_WARN("Index %s is stored in InnoDB on this server only, and %lld server(s) "
                   "read this server's binary log. Each replica keeps its own copy of the "
                   "index and must be writable for it; a read-only replica refuses it. "
                   "Set myvector_index_replication=ON on every server to replicate the "
                   "index instead.",
                   vecid, n);
    /* A SIGNAL carries 128 characters. */
    return "replicas are connected: a storage=innodb index is not replicated unless "
           "myvector_index_replication=ON on every server";
}

/* ---- replicated mode: following another server's index (RFC-005 4.10) ---- */

std::string HNSWMemoryIndex::writeProblem(const char* action) {
    IndexStore* st = myvector_index_store();
    if (st == nullptr || !m_storageValid || !(m_declaredInnodb || isInnoDB()))
        return "";
    /* The column says files, and what is in memory is the copy another
     * server keeps in InnoDB for a while (4.11): a build here writes this
     * server's own files and no row. */
    if (!strcmp(action, "build") && !m_declaredInnodb && m_follower)
        return "";
    return st->writeProblem(m_name, !strcmp(action, "build")  ? IndexStore::Write::Build
                                    : !strcmp(action, "drop") ? IndexStore::Write::Drop
                                                              : IndexStore::Write::Save);
}

/* followProblem - record why the index is not following ("" if it is), for
 * MYVECTOR_INDEX_STATUS, and log it when it changes. */
void HNSWMemoryIndex::followProblem(const std::string& what) {
    {
        std::lock_guard<std::mutex> l(m_followMutex);
        m_followError = what;
    }
    if (what == m_followLogged)
        return;
    m_followLogged = what;
    if (!what.empty())
        MYVEC_LOG_ERROR("Index %s: not following its writer: %s", m_name.c_str(),
                        what.c_str());
}

/* followReload - load the published generation whole, reading it without a
 * lock, and put it in place if the graph is still the one that was looked at
 * (epoch). False if it was not loaded. */
bool HNSWMemoryIndex::followReload(unsigned long long epoch, const std::string* adopt_path) {
    StoreRead r;
    auto started = std::chrono::steady_clock::now();
    readFromStore(&r);
    std::unique_lock<std::shared_mutex> g(m_graphLock);
    if (m_graphEpoch != epoch || m_buildsRunning > 0) {
        r.discard();  // loaded, built or dropped meanwhile: look again next time
        return false;
    }
    /* adopt_path: the graph being served is this server's own file index,
     * and the writer has moved the index to InnoDB (4.11). It is replaced
     * here, backend and all, under the one lock: no checkpoint of the file
     * index may run on the writer's graph. */
    const bool adopt = adopt_path != nullptr && graphUsable() && !m_innodb;
    if (adopt)
        finishCheckpointLocked();
    setStorageError("");
    /* The replacement was read into an object of its own: if it is no good,
     * the graph being served is still what it was. Only a graph a checkpoint
     * was half applied to has nothing to keep. */
    if (r.status != IndexStore::LoadStatus::Ok && graphUsable()) {
        /* A graph this server wrote until a moment ago (m_followWhole) is
         * kept as well: it holds the changes of this server's own table, and
         * unloading it would turn a read that failed into no index at all. */
        std::string why =
            (r.err.empty() ? std::string("its stored index could not be loaded") : r.err) +
            (adopt ? std::string("; still serving this server's own file index")
             : m_followWhole
                 ? std::string("; still serving the graph this server had as its writer")
                 : "; still serving checkpoint " + std::to_string(m_storePos.ckpt_seq) +
                       " of generation " + std::to_string(m_storePos.generation));
        r.discard();
        g.unlock();
        followProblem(why);
        return false;
    }
    const std::string gtids = r.gtids;
    if (!installFromStore(&r, true)) {
        std::string why = storageError();
        g.unlock();
        followProblem(why.empty() ? "it has no stored index" : why);
        return false;
    }
    if (adopt) {
        m_innodb = true;
        /* installFromStore() saw a file index, which has no base set: the
         * catch-up of the copy starts here. */
        if (m_follower)
            catchupFrom(gtids);
        m_fileGap = false;
        m_awaitActive = false;
        cancelMigration();
        removeFiles(*adopt_path);
        {
            /* As finishSwitch(): the index is what its comment says now, if
             * storage= is all that changed. */
            std::lock_guard<std::mutex> l(m_optionsMutex);
            bool comment_innodb = false;
            MyVectorOptions seen(m_comment);
            if (myvector_parse_storage(seen.getOption("storage"), &comment_innodb) &&
                comment_innodb && seen.sameExcept(MyVectorOptions(m_options), "storage"))
                m_options = m_comment;
        }
        MYVEC_LOG_INFO("Index %s: its writer moved it to InnoDB; this server follows "
                       "that copy now, and its own files are removed.",
                       m_name.c_str());
    }
    MYVEC_LOG_INFO("Index %s: loaded generation %llu, checkpoint %llu, from its writer "
                   "%s in %lld ms. Rows: %lu.",
                   m_name.c_str(), m_storePos.generation, m_storePos.ckpt_seq,
                   m_writerUuid.c_str(),
                   (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - started).count(),
                   (unsigned long)m_n_rows.load());
    return true;
}

/* followExport - innodb -> file on a follower (RFC-005 4.11): the graph it
 * follows, which is the writer's last checkpoint of the row's generation, is
 * written to this server's own files and is a file-backed index of this
 * server's from then on. Nothing is written to the tables. False, with *why
 * empty, if the graph changed meanwhile (the next poll looks again). */
bool HNSWMemoryIndex::followExport(const IndexStore::Followed& row, const std::string& path,
                                   unsigned long long epoch, std::string* why) {
    why->clear();
    const string filename = MyVectorIndexBase(path, m_name) + ".hnsw.index";
    auto started = std::chrono::steady_clock::now();
    {
        /* Shared: searches go on. Only this thread changes a follower's
         * graph, and a build or refresh, which would, is counted. */
        std::shared_lock<std::shared_mutex> g(m_graphLock);
        auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
        if (m_graphEpoch != epoch || m_buildsRunning > 0 || !m_follower || !m_innodb ||
            disk == nullptr || !graphUsable())
            return false;
        if (m_storePos.generation != row.generation || m_storePos.ckpt_seq != row.ckpt_seq)
            return false;
        string ck;
        getCheckPointString(ck);
        const std::string before = disk->getExportGen();
        try {
            disk->setCheckPointId(ck);
            disk->setExportGen(std::to_string(row.generation));
            disk->saveIndex(filename);
        } catch (const std::exception& e) {
            disk->setExportGen(before);
            *why = std::string("writing the index files failed: ") + e.what();
            MYVEC_LOG_ERROR("Index %s: %s", m_name.c_str(), why->c_str());
            return false;
        }
        /* As finishSwitch(). */
        *why = myvector_sync_index_dir(path, m_name);
        if (!why->empty()) {
            disk->setExportGen(before);
            return false;
        }
    }
    std::unique_lock<std::shared_mutex> g(m_graphLock);
    if (m_graphEpoch != epoch || m_buildsRunning > 0 || !m_follower || m_declaredInnodb) {
        /* The graph was replaced while the lock was let go, or the column
         * names InnoDB again. If the index is still on InnoDB, what was
         * written is not the graph that is here: without the files a later
         * load reads the stored copy. If it is on files now, they are the
         * files it was loaded from a moment ago (a load found the export),
         * or the ones a build of this server's has written since: kept. */
        if (m_innodb && m_buildsRunning == 0)
            removeFiles(path);
        return false;
    }
    m_innodb = false;
    m_follower = false;
    m_followWhole = false;
    m_fileGap = false;
    m_awaitActive = false;
    m_storedOnce = false;
    m_storePos = IndexStore::Position();
    m_needFullSave = false;
    m_isDirty = false;
    m_graphEpoch = nextGraphEpoch();
    cancelMigration();
    {
        std::lock_guard<std::mutex> l(m_optionsMutex);
        bool comment_innodb = true;
        MyVectorOptions seen(m_comment);
        if (myvector_parse_storage(seen.getOption("storage"), &comment_innodb) &&
            !comment_innodb && seen.sameExcept(MyVectorOptions(m_options), "storage"))
            m_options = m_comment;
    }
    MYVEC_LOG_INFO("Index %s: its writer %s moved it to files; this server wrote the "
                   "index to its own files (generation %llu, %lld ms) and no longer "
                   "follows. Rows: %lu.",
                   m_name.c_str(), row.writer_uuid.c_str(), row.generation,
                   (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - started).count(),
                   (unsigned long)m_n_rows);
    return true;
}

/* followStored - one poll of a follower (4.10, steps 1 to 5). row is what
 * index_meta says now; only the follower thread calls this. */
void HNSWMemoryIndex::followStored(const IndexStore::Followed& row, const std::string& path,
                                   int wait_timeout_sec) {
    IndexStore* st = myvector_index_store();
    if (st == nullptr || !m_storageValid || row.writer)
        return;
    using RS = IndexStore::RowState;
    /* innodb -> file (4.11): the writer keeps the stored copy, complete and
     * unchanging, for a while. It is followed as an active one is; and once
     * this server's column says files, it is written to this server's files. */
    const bool toFile = row.state == RS::MigratingToFile && row.format == 2;
    const bool declared = m_declaredInnodb;
    /* Otherwise a file index of this server's has nothing to do with the
     * row; except that a stored copy it still answers from (an online index
     * it could not write to its files) ends with the row. */
    const bool onlyUnload = !declared && !toFile;
    if (onlyUnload && row.state != RS::Dropped)
        return;
    using DS = IndexStore::DeltaStatus;
    const auto now = std::chrono::steady_clock::now();
    enum { kNothing, kUnload, kFirstLoad, kReload, kDelta, kDemote, kAdopt, kExport, kStays }
        todo = kNothing;
    IndexStore::Position from;
    unsigned long long epoch = 0;
    bool renamed = false;
    bool staleFiles = false;
    bool resume = false;
    {
        std::shared_lock<std::shared_mutex> g(m_graphLock);
        epoch = m_graphEpoch;
        from = m_storePos;
        const bool following = graphUsable() && m_innodb && m_follower;
        /* Catch-up was paused for a checkpoint that then was not applied
         * (the row is at the graph's checkpoint again): it goes on from the
         * base set it had, and the listener starts again for it. */
        if (following && !m_followWhole && row.generation == from.generation &&
            row.ckpt_seq == from.ckpt_seq) {
            std::lock_guard<std::mutex> l(m_gtidMutex);
            resume = m_catchupPaused;
        }
        /* This server stored the graph it has, and another one writes the
         * rows now (it took over, 4.10): from writer to follower. */
        const bool was_writer = graphUsable() && m_innodb && m_storedOnce && !m_follower;
        /* A build of this index is adding rows to the graph here: its role
         * and its graph stay as they are until the build has ended (the
         * build's save is refused by the store if another server writes
         * the rows). m_storedOnce outlives rebuildIndex(), so without this
         * a build's graph would be demoted under the build. */
        if (m_buildsRunning > 0 || m_isParallelBuild)
            todo = kNothing;
        else if (was_writer && row.format == 2 &&
            (row.state == RS::Active || row.state == RS::Dropped))
            todo = kDemote;
        else if (was_writer)
            todo = kNothing;
        else if (row.state == RS::Dropped) {
            /* A graph of files that were not written for the generation
             * that was the index when its copy was removed (this server was
             * not there for a move back to InnoDB and the next one to
             * files): older than the index, and a load refuses those files.
             * Not a newer one: the row was read before the graph, and a
             * load may have put in the files of a later generation since. */
            auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
            staleFiles = !following && !declared && row.format == 2 && row.ckpt_seq != 0 &&
                         graphUsable() && !m_innodb &&
                         (disk == nullptr || disk->getExportGen().empty() ||
                          strtoull(disk->getExportGen().c_str(), nullptr, 10) <
                              row.generation);
            todo = following || staleFiles ? kUnload : kNothing;
        }
        else if (!(row.state == RS::Active || toFile) || row.format != 2)
            todo = kNothing;  // nothing a follower can use
        else if (!following && toFile && !declared) {
            /* The column says files. A graph that is here and was written
             * to this server's files for the row's generation (its export,
             * or a build of its own since) is the index. Any other one is
             * older than the copy that is kept (this server was not there
             * when the index was stored): the load reads that copy, or this
             * server's files if there is no graph. */
            auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
            const bool own = graphUsable() && !m_innodb && disk != nullptr &&
                             disk->getExportGen() == std::to_string(row.generation);
            todo = own ? kNothing : kFirstLoad;
        }
        else if (!following)
            /* A file index of this server's own is served until the
             * writer's copy has been read (4.11); nothing loaded is loaded
             * as ever. (Not under a build: see above, and where the graph
             * is replaced.) */
            todo = graphUsable() && !m_innodb ? kAdopt : kFirstLoad;
        else if (m_followWhole || row.generation != from.generation ||
                 row.ckpt_seq < from.ckpt_seq)
            todo = kReload;
        else if (row.ckpt_seq > from.ckpt_seq)
            todo = kDelta;
        else if (toFile && !declared)
            /* The graph is the writer's last checkpoint, which is all of
             * the index it moved. An online index goes on from this
             * server's own binlog, and is written at a point the binlog
             * listener chooses (kStays, below). */
            todo = m_incrUpdates ? kStays : kExport;
        if (onlyUnload && todo != kUnload)
            todo = kNothing;
        renamed = following && row.format == 2 && (row.state == RS::Active || toFile) &&
                  row.writer_uuid != m_writerUuid;
    }
    if (renamed) {
        /* Another server took the index over from the one this server
         * followed. The graph is the same; who writes it is not. */
        std::unique_lock<std::shared_mutex> g(m_graphLock);
        if (m_graphEpoch == epoch && m_follower) {
            MYVEC_LOG_INFO("Index %s: %s writes it now (it was %s); this server follows on.",
                           m_name.c_str(), row.writer_uuid.c_str(), m_writerUuid.c_str());
            m_writerUuid = row.writer_uuid;
        }
    }
    if (resume) {
        std::shared_lock<std::shared_mutex> g(m_graphLock);
        std::unique_lock<std::shared_mutex> gate(m_writeGate);
        std::lock_guard<std::mutex> l(m_gtidMutex);
        if (m_graphEpoch == epoch && m_follower && m_catchupPaused) {
            m_catchupPaused = false;
            m_baseKnown = true;
            m_catchupPending = true;
        }
    }
    if (todo == kNothing)
        return;
    if (todo == kDemote) {
        /* What was applied here since the last checkpoint is given up: the
         * new writer's graph is the index now. A checkpoint being written
         * ends first (it fails at the writer check, or was published before
         * the role changed and is part of what the new writer has). */
        std::unique_lock<std::shared_mutex> g(m_graphLock);
        if (m_graphEpoch != epoch || m_buildsRunning > 0)
            return;
        finishCheckpointLocked();
        m_follower = true;
        m_writerUuid = row.writer_uuid;
        catchupStop("");  // the binlog workers skip it until its writer's graph is loaded
        m_isDirty = false;
        m_followWhole = true;  // the graph holds changes no checkpoint has
        m_graphEpoch = nextGraphEpoch();
        epoch = m_graphEpoch;
        g.unlock();
        MYVEC_LOG_INFO("Index %s: %s writes it now; this server follows, and gives up "
                       "what it applied since its last checkpoint.",
                       m_name.c_str(), row.writer_uuid.c_str());
        if (row.state == RS::Dropped)
            todo = kUnload;
        else
            todo = kReload;
        m_followRetryAt = std::chrono::steady_clock::time_point();
    }
    if (todo == kUnload) {
        std::unique_lock<std::shared_mutex> g(m_graphLock);
        if (m_graphEpoch != epoch || m_buildsRunning > 0)
            return;
        delete m_alg_hnsw;
        delete m_space;
        m_alg_hnsw = nullptr;
        m_space = nullptr;
        m_storedOnce = false;
        m_storePos = IndexStore::Position();
        m_graphEpoch = nextGraphEpoch();
        m_unloadGen = row.generation;
        if (onlyUnload) {
            /* The column says files, and this server has none of its own. */
            m_innodb = false;
            m_follower = false;
            m_followWhole = false;
        }
        g.unlock();
        if (staleFiles) {
            MYVEC_LOG_WARN("Index %s: its files here are older than the index its writer "
                           "%s moved to files (generation %llu), whose copy in InnoDB is "
                           "removed; unloaded. Build it here with MYVECTOR_INDEX_BUILD.",
                           m_name.c_str(), row.writer_uuid.c_str(), row.generation);
            setStorageError("its files were not written for the index's current "
                            "generation (" + std::to_string(row.generation) + "), and its "
                            "writer has removed the copy in InnoDB. Build it here with "
                            "MYVECTOR_INDEX_BUILD");
        } else if (onlyUnload) {
            MYVEC_LOG_WARN("Index %s: its writer %s moved it to files and has removed the "
                           "copy in InnoDB this server answered from; unloaded. Build it "
                           "here with MYVECTOR_INDEX_BUILD.",
                           m_name.c_str(), row.writer_uuid.c_str());
            setStorageError("its writer moved it to files and removed the copy in InnoDB; "
                            "this server has no files of it. Build it here with "
                            "MYVECTOR_INDEX_BUILD");
        } else {
            MYVEC_LOG_INFO("Index %s: dropped on its writer %s; unloaded.", m_name.c_str(),
                           row.writer_uuid.c_str());
        }
        followProblem("");
        return;
    }
    if (todo == kStays) {
        /* An online index (4.11, fifth part). Where the row changes after
         * the checkpoint are applied from this server's binary log (4.10,
         * Phase 2c), the graph is, at the right moment, all of the index:
         * the binlog listener is asked to write it to this server's files
         * (followExportOnline()). Where they are not, it can't be. */
        bool on = false;
        std::string off;
        {
            std::shared_lock<std::shared_mutex> g(m_graphLock);
            if (m_graphEpoch != epoch)
                return;
            std::lock_guard<std::mutex> l(m_gtidMutex);
            on = m_baseKnown || m_catchupPaused;
            off = m_catchupOff;
        }
        if (on) {
            {
                std::lock_guard<std::mutex> l(m_migMutex);
                if (m_exportGen != row.generation || m_exportSeq != row.ckpt_seq) {
                    m_exportGen = row.generation;
                    m_exportSeq = row.ckpt_seq;
                    m_exportNext = std::chrono::steady_clock::time_point();
                    m_exportWaiting = "waiting for the binlog listener (if it is not "
                                      "running, build the index here with "
                                      "MYVECTOR_INDEX_BUILD)";
                }
            }
            followProblem("");
            return;
        }
        {
            std::lock_guard<std::mutex> l(m_migMutex);
            m_exportGen = 0;
            m_exportWaiting.clear();
        }
        followProblem("its column says storage=file now, and the index cannot be written "
                      "to this server's files: the changes since its writer's last "
                      "checkpoint are not applied here" +
                      (off.empty() ? std::string() : " (" + off + ")") +
                      ". Build it here with MYVECTOR_INDEX_BUILD. This server answers "
                      "from the copy its writer keeps in InnoDB until that is removed");
        return;
    }
    if (todo != kDelta && now < m_followRetryAt)
        return;  // a load failed a moment ago
    if (todo == kExport) {
        std::string why;
        if (followExport(row, path, epoch, &why))
            followProblem("");
        else if (!why.empty()) {
            followProblem("it could not be written to this server's files (" + why +
                          "); still answering from the copy its writer keeps in InnoDB");
            m_followRetryAt = now + std::chrono::seconds(10);
        }
        return;
    }
    if (todo == kFirstLoad) {
        if (loadIndex(path, true)) {
            followProblem("");
            return;
        }
        std::string why = storageError();
        followProblem(why.empty() ? "it could not be loaded (see the server log)" : why);
        m_followRetryAt = now + std::chrono::seconds(10);
        return;
    }
    if (todo == kDelta) {
        IndexStore::StoredDelta d;
        std::string err;
        /* What catch-up changed in memory is read back with the checkpoint,
         * and nothing more is changed until it is applied. */
        IndexStore::Delta local;
        if (!followPause(&local, epoch))
            return;  // loaded, built or dropped meanwhile: look again next time
        DS status = st->loadDelta(m_name, from, g_checkpoint_buffer_bytes.load(), local, &d,
                                  &err);
        if (status == DS::Unchanged)
            return;
        if (status == DS::NotReady) {
            /* The applier has not committed all of the checkpoint's rows:
             * the earlier checkpoint stays the index meanwhile. */
            if (!m_followShort) {
                m_followShort = true;
                m_followShortReported = false;
                m_followShortSince = now;
            } else if (!m_followShortReported &&
                       now - m_followShortSince > std::chrono::seconds(wait_timeout_sec)) {
                m_followShortReported = true;
                followProblem("after " + std::to_string(wait_timeout_sec) + " s only " + err +
                              " by replication (myvector_follower_wait_timeout); still "
                              "serving checkpoint " + std::to_string(from.ckpt_seq));
            }
            return;
        }
        m_followShort = false;
        if (status == DS::Failed || status == DS::Unavailable) {
            followProblem("checkpoint " + std::to_string(row.ckpt_seq) +
                          " could not be read: " + err);
            return;
        }
        if (status == DS::Ok) {
            auto started = std::chrono::steady_clock::now();
            std::unique_lock<std::shared_mutex> g(m_graphLock);
            auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
            if (m_graphEpoch != epoch || disk == nullptr || !m_follower)
                return;
            bool changed = false;
            std::string failure;
            try {
                disk->applyStoredDelta(d.header, d.node_count, d.vectors, d.links, d.upper,
                                       m_followNodes, &changed);
            } catch (const std::exception& e) {
                failure = e.what();
            }
            if (failure.empty()) {
                /* The graph is the writer's again: nothing in it is this
                 * server's change, and catch-up goes on from this checkpoint. */
                disk->clearFlushList();
                m_isDirty = false;
                m_followNodes = d.node_count;
                catchupFrom(d.gtids);
                d.at.follower = true;
                d.at.writer_uuid = from.writer_uuid;
                m_storePos = d.at;
                setUpdateTs(d.update_ts);
                m_n_rows = disk->getCurrentElementCount() - disk->getDeletedCount();
                g.unlock();
                MYVEC_LOG_INFO("Index %s: applied checkpoint %llu of generation %llu from "
                               "its writer: %zu vector chunks, %zu link chunks, %zu upper "
                               "rows, %zu bytes; searches waited %lld ms. Nodes: %zu.",
                               m_name.c_str(), d.at.ckpt_seq, d.at.generation,
                               d.vectors.size(), d.links.size(), d.upper.size(), d.bytes,
                               (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - started).count(),
                               d.node_count);
                followProblem("");
                return;
            }
            /* The checkpoint does not fit the graph in memory. If the graph
             * was changed by then it is neither checkpoint: searches refuse
             * it until the reload below has replaced it. */
            if (changed)
                m_graphFailed = true;
            g.unlock();
            MYVEC_LOG_WARN("Index %s: checkpoint %llu could not be applied to the graph in "
                           "memory (%s); loading the index whole.",
                           m_name.c_str(), d.at.ckpt_seq, failure.c_str());
        }
        /* Ok that did not apply, TooLarge or Reload: the whole index. */
        if (now < m_followRetryAt)
            return;
    }
    if (followReload(epoch, todo == kAdopt ? &path : nullptr))
        followProblem("");
    else
        m_followRetryAt = now + std::chrono::seconds(10);
}

string HNSWMemoryIndex::getStatus() {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::stringstream ss;

    ss << endl;
    ss << "Vector Index : " << m_name << endl;
    ss << "Type : " << m_type << endl;
    ss << "Dimension : " << m_dim << endl;
    /* HNSW_BV always searches with Hamming distance (see getSpace()),
     * independent of m_dist/the "dist" option -- report that, not the
     * generic (and here misleading, since it's never actually used)
     * m_dist default of "L2". */
    ss << "Distance : " << (m_type == "HNSW_BV" ? "Hamming" : m_dist) << endl;
    ss << "Max. Capacity : " << m_size << endl;
    ss << "M = " << m_M << endl;
    ss << "Storage : " << (isInnoDB() ? "innodb" : "file") << endl;
    if (isInnoDB() && myvector_index_store() != nullptr &&
        myvector_index_store()->replicated()) {
        /* RFC-005 4.10: who writes the stored rows, and for a follower which
         * of the writer's checkpoints the graph in memory is. */
        if (m_follower) {
            ss << "Replication : follower of " << m_writerUuid << endl;
            if (m_alg_hnsw)
                ss << "Following : generation " << m_storePos.generation << ", checkpoint "
                   << m_storePos.ckpt_seq << endl;
            if (m_alg_hnsw && usesGtids()) {
                /* Phase 2c: whether the row changes after that checkpoint
                 * are applied here, from this server's binary log. */
                std::lock_guard<std::mutex> l(m_gtidMutex);
                if (m_baseKnown && !m_catchupPending)
                    ss << "Catch-up : on" << endl;
                else if (m_baseKnown)
                    ss << "Catch-up : starting (waiting for the binlog listener)" << endl;
                else if (m_catchupPaused)
                    ss << "Catch-up : paused (a checkpoint is being applied)" << endl;
                else
                    ss << "Catch-up : off"
                       << (m_catchupOff.empty() ? "" : " (" + m_catchupOff + ")") << endl;
            }
            {
                std::lock_guard<std::mutex> l(m_migMutex);
                if (m_exportGen != 0)
                    ss << "Move to files : " << m_exportWaiting << endl;
            }
        } else {
            ss << "Replication : writer" << endl;
        }
        std::string problem = myvector_follow_problem();
        {
            std::lock_guard<std::mutex> l(m_followMutex);
            if (problem.empty())
                problem = m_followError;
        }
        if (!problem.empty())
            ss << "Not following : " << problem << endl;
    }
    if (!graphUsable()) {
        std::string why = storageError();
        if (!why.empty())
            ss << "Not loaded : " << why << endl;
    }
    if (long long since = m_keptSince.load()) {
        /* RFC-005 4.11: this server moved the index to files, and keeps the
         * copy in InnoDB for the replicas to write their own from. */
        ss << "Stored copy : kept until " << myvector_kept_until(since)
           << " for replicas (a move to files)" << endl;
    }
    {
        std::lock_guard<std::mutex> l(m_migMutex);
        const char* to = m_mig.to_innodb ? "innodb" : "file";
        if (m_mig.wanted)
            ss << "Migration : to " << to << ", " << m_mig.waiting << endl;
        else if (!m_mig.error.empty())
            ss << "Migration : to " << to << " failed (" << m_mig.error
               << "); call MYVECTOR_INDEX_MIGRATE" << endl;
        else if (m_follower)
            ;  // its writer moves it; what this server does is said above
        else if (m_awaitActive || isInnoDB() != m_declaredInnodb)
            ss << "Migration : to " << (isInnoDB() ? "innodb" : "file")
               << " not finished; call MYVECTOR_INDEX_MIGRATE again" << endl;
    }

    if (m_alg_hnsw) {
        ss << "Element Data Size : "
           << (dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw))
                  ->size_data_per_element_
           << endl;
        auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
        ss << "Current Rows : "
           << (disk->cur_element_count - disk->getDeletedCount())
           << endl;
        ss << "Searches : " << m_n_searches << endl;
    }
    if (m_n_rejected)
        ss << "Rows rejected (index full) : " << m_n_rejected << endl;

    return ss.str();
}

/* KeySetFilter - hnswlib filter that accepts only labels in a key set */
class KeySetFilter : public hnswlib::BaseFilterFunctor {
public:
    explicit KeySetFilter(const unordered_set<KeyTypeInteger>& keys)
        : m_keys(keys) {}
    bool operator()(hnswlib::labeltype id) override {
        return m_keys.count(id) != 0;
    }

private:
    const unordered_set<KeyTypeInteger>& m_keys;
};

bool HNSWMemoryIndex::searchVectorNN(VectorPtr qvec,
                                     int dim,
                                     vector<KeyTypeInteger>& keys,
                                     int n,
                                     const unordered_set<KeyTypeInteger>* allowed,
                                     int ef_search) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    priority_queue<pair<FP32, hnswlib::labeltype>> result;

    /* No graph: opened but never built or loaded, or the load failed (#265);
     * or an insert failed part-way through a graph change (#285). The callers
     * report the error; searching would dereference null or a broken graph.
     * graphUsable(), not isReady(): m_graphLock is already held. */
    if (!graphUsable())
        return false;

    auto* disk_hnsw =
        dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
    /* HNSW_BV stores dim/8 bytes per vector, so it cannot be read back as
     * FP32 values: it always takes the graph path below.
     */
    if (allowed && disk_hnsw && m_type == "HNSW" &&
        allowed->size() <= MYVECTOR_FILTER_EXACT_THRESHOLD) {
        /* Few allowed rows: an exact scan over just those rows is cheap, and
         * a graph walk that must skip most nodes loses recall.
         */
        hnswlib::DISTFUNC<float> distfn = m_space->get_dist_func();
        void* distparam = m_space->get_dist_func_param();
        for (KeyTypeInteger key : *allowed) {
            vector<FP32> v;
            try {
                v = disk_hnsw->getDataByLabel<FP32>(key);
            } catch (const std::runtime_error&) {
                continue;  /// key not in the index (or deleted)
            }
            FP32 dist = distfn(qvec, v.data(), distparam);
            if (result.size() < (size_t)n)
                result.push({dist, key});
            else if (dist < result.top().first) {
                result.pop();
                result.push({dist, key});
            }
        }
    } else {
        /* ef_search applies to this call only; the index's ef_ is not changed,
         * because other queries read it concurrently (#165). */
        static const unordered_set<KeyTypeInteger> kNoKeys;  // unused if !allowed
        KeySetFilter filter(allowed ? *allowed : kNoKeys);
        hnswlib::BaseFilterFunctor* isIdAllowed = allowed ? &filter : nullptr;
        if (ef_search > 0 && disk_hnsw)
            result = disk_hnsw->searchKnnEf(qvec, n, (size_t)ef_search, isIdAllowed);
        else
            result = m_alg_hnsw->searchKnn(qvec, n, isIdAllowed);
    }

    keys.clear();
    tls_distances->clear();
    while (!result.empty()) {
        keys.push_back(result.top().second);
        (*tls_distances)[result.top().second] =
            result.top().first;  /// pkid -> distance
        result.pop();
    }

    reverse(keys.begin(), keys.end());  // nearest to farthest
    m_n_searches++;
    return true;
}

void HNSWMemoryIndex::getLastUpdateCoordinates(string& binlogFile,
                                               size_t& binlogPosition) {
    std::lock_guard<std::mutex> l(m_coordMutex);
    binlogFile = m_binlogFile;
    binlogPosition = m_binlogPosition;
}

void HNSWMemoryIndex::setLastUpdateCoordinates(const string& binlogFile,
                                               const size_t& binlogPosition) {
    std::lock_guard<std::mutex> l(m_coordMutex);
    m_binlogFile = binlogFile;
    m_binlogPosition = binlogPosition;
    MYVEC_LOG_DEBUG(
        "setLastUpdateCoordinates %s %lu", binlogFile.c_str(), binlogPosition);
}

// Parallel HNSW index load (hnswlib:example_search_mt.cpp)
template <class Function>
inline void ParallelFor(size_t start,
                        size_t end,
                        size_t numThreads,
                        Function fn) {
    MYVEC_LOG_DEBUG("Entered ParallelFor %lu %lu t=%lu", start, end, numThreads);
    if (numThreads == 0) {
        numThreads = thread::hardware_concurrency();
    }

    if (numThreads == 1) {
        for (size_t id = start; id < end; id++) {
            fn(id, 0);
        }
    } else {
        vector<thread> threads;
        atomic<size_t> current(start);

        // keep track of exceptions in threads
        // https://stackoverflow.com/a/32428427/1713196
        exception_ptr lastException = nullptr;
        mutex lastExceptMutex;

        for (size_t threadId = 0; threadId < numThreads; ++threadId) {
            threads.push_back(thread([&, threadId] {
                while (true) {
                    size_t id = current.fetch_add(1);

                    if (id >= end) {
                        break;
                    }

                    try {
                        fn(id, threadId);
                    } catch (...) {
                        unique_lock<mutex> lastExcepLock(lastExceptMutex);
                        lastException = current_exception();
                        /*
                         * This will work even when current is the largest value
                         * that size_t can fit, because fetch_add returns the
                         * previous value before the increment (what will result
                         * in overflow and produce 0 instead of current + 1).
                         */
                        current = end;
                        break;
                    }
                }
            }));
        }
        for (auto& thread : threads) {
            thread.join();
        }
        if (lastException) {
            rethrow_exception(lastException);
        }
    }
}

bool HNSWMemoryIndex::startParallelBuild(int nthreads) {
    m_batch.clear();
    m_batchkeys.clear();
    m_isParallelBuild = true;
    m_threads = nthreads;
    return true;
}

/* addPointChecked - add one row to the graph. hnswlib throws (for example
 * "The number of elements exceeds the specified limit" once size= rows are in
 * the graph); an exception escaping a UDF or the binlog worker thread
 * terminates mysqld (#285). Count the row as rejected and report false
 * instead. Updating a key that is already in the graph needs no new slot and
 * still succeeds on a full graph. */
bool HNSWMemoryIndex::addPointChecked(const void* data, KeyTypeInteger id) {
    /* hnswlib's capacity check runs before it changes the graph, so that
     * refusal leaves the graph intact: the row is simply not added. */
    static const char* const kFull =
        "The number of elements exceeds the specified limit";
    if (m_graphFailed)
        return false;  /// no more changes to a graph that is already broken
    try {
        m_alg_hnsw->addPoint(data, id);
        return true;
    } catch (const std::exception& e) {
        if (!strcmp(e.what(), kFull)) {
            if (m_n_rejected++ == 0)
                MYVEC_LOG_WARN("Index %s: row %zu not added (%s). The index holds"
                               " at most size=%d rows; rebuild it with a larger"
                               " size.",
                               m_name.c_str(), (size_t)id, e.what(), m_size);
        } else if (!m_graphFailed.exchange(true)) {
            /* Anything else (e.g. an allocation failure) may have happened after
             * the element was registered: don't search a half-inserted graph. */
            MYVEC_LOG_ERROR("Index %s: adding row %zu failed (%s); the index is "
                            "unusable until it is rebuilt with "
                            "MYVECTOR_INDEX_BUILD.",
                            m_name.c_str(), (size_t)id, e.what());
        }
        return false;
    }
}

bool HNSWMemoryIndex::flushBatchSerial() {
    MYVEC_LOG_DEBUG("flushBatchSerial %lu", m_batchkeys.size());
    for (unsigned int i = 0; i < m_batchkeys.size(); i++) {
        if (!addPointChecked((void*)&(m_batch[i * m_space->get_data_size()]),
                             m_batchkeys[i]) && m_n_rows > 0)
            m_n_rows--;  /// counted by insertVector() when it was batched
    }
    // Mirror flushBatchParallel(): once the pending rows are in the in-memory graph,
    // this batch is consumed regardless of whether the caller's later on-disk save
    // succeeds. Leaving it unset caused saveIndex() to re-add the same stale rows on
    // every subsequent save after a failed one (they were never cleared here).
    m_batch.clear();
    m_batchkeys.clear();
    return true;
}

bool HNSWMemoryIndex::flushBatchParallel() {
    MYVEC_LOG_DEBUG("Entered flushBatchParallel for (%s), nthreads = %d, sz = %u",
                m_name.c_str(),
                m_threads,
                (unsigned int)m_batchkeys.size());
    /* Add data to index - HNSW multi-threaded example from
     * hnswlib:example_search_mt.cpp.
     */
    ParallelFor(
        0, m_batchkeys.size(), m_threads, [&](size_t row, size_t threadId) {
            if (!addPointChecked(
                    (void*)&(m_batch[row * m_space->get_data_size()]),
                    m_batchkeys[row]) && m_n_rows > 0)
                m_n_rows--;  /// counted by insertVector() when it was batched
        });

    m_batch.clear();
    m_batchkeys.clear();

    return true;
}

bool HNSWMemoryIndex::insertVector(VectorPtr vec, int dim, KeyTypeInteger id) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::shared_lock<std::shared_mutex> gate(m_writeGate);
    return insertVectorLocked(vec, dim, id);
}

/* m_graphLock and m_writeGate held shared. */
bool HNSWMemoryIndex::insertVectorLocked(VectorPtr vec, int dim, KeyTypeInteger id) {
    (void)dim;
    FP32* fvec = static_cast<FP32*>(vec);
    if (m_isParallelBuild) {
        // m_batch.insert(m_batch.end(), fvec, fvec + m_dim);
        m_batch.insert(
            m_batch.end(), (char*)vec, ((char*)vec + m_space->get_data_size()));
        m_batchkeys.push_back(id);

        if (m_batchkeys.size() == HNSW_PARALLEL_BUILD_UNIT_SIZE) {
            flushBatchParallel();
        }
    } else {
        if (!m_alg_hnsw)
            return false;  /// not built or loaded yet (#187)
        if (!addPointChecked(fvec, id))
            return false;  /// graph full (#285); counted in m_n_rejected
    }

    m_n_rows++;  // atomic
    m_isDirty = true;
    return true;
}

/* deleteVector - mark the key deleted (online DELETE/UPDATE). The node stays in
 * the graph; searches skip it, and the mark is written at the next checkpoint.
 * A later insertVector() of the same key clears the mark and updates the vector.
 */
bool HNSWMemoryIndex::deleteVector(KeyTypeInteger id) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::shared_lock<std::shared_mutex> gate(m_writeGate);
    return deleteVectorLocked(id);
}

/* m_graphLock and m_writeGate held shared. */
bool HNSWMemoryIndex::deleteVectorLocked(KeyTypeInteger id) {
    auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
    if (!disk || m_isParallelBuild)
        return false;
    try {
        disk->markDelete(id);
    } catch (const std::runtime_error&) {
        return false;  /// key not in the index, or already deleted
    }
    if (m_n_rows > 0)
        m_n_rows--;
    m_isDirty = true;
    return true;
}

/* ---- moving between files and InnoDB (RFC-005 4.11) ---- */

bool isAfter(const string& binlogfile2, const size_t binlogpos2,
             const string& binlogfile1, const size_t binlogpos1);

static bool myvector_parse_storage(const std::string& text, bool* innodb) {
    std::string t = text;
    transform(t.begin(), t.end(), t.begin(),
              [](unsigned char c) { return static_cast<char>(tolower(c)); });
    if (t.empty() || t == "file") {
        *innodb = false;
        return true;
    }
    *innodb = true;
    return t == "innodb";
}

void HNSWMemoryIndex::noteComment(const std::string& options) {
    bool innodb = false;
    if (!myvector_parse_storage(MyVectorOptions(options).getOption("storage"), &innodb))
        return;  // an unknown storage is refused where the comment is acted on
    std::lock_guard<std::mutex> l(m_optionsMutex);
    m_comment = options;
    m_declaredInnodb = innodb;
}

/* m_graphLock held exclusively. A waiting migrate() is told. */
void HNSWMemoryIndex::cancelMigration() {
    std::lock_guard<std::mutex> l(m_migMutex);
    if (m_mig.wanted) {
        std::shared_ptr<Migration::Outcome> out = m_mig.outcome;
        m_mig = Migration();
        m_mig.done = true;
        m_mig.error = "the index was reloaded, rebuilt or dropped meanwhile";
        if (out) {
            out->done = true;
            out->error = m_mig.error;
        }
        m_migCv.notify_all();
    } else {
        m_mig.error.clear();
    }
}

void HNSWMemoryIndex::removeFiles(const string& path) {
    const string base = MyVectorIndexBase(path, m_name) + ".hnsw.index";
    for (const char* suffix : {"", ".links", ".links.data", ".status", ".ckpt.state"})
        myvector_unlink((base + suffix).c_str());
}

/* switchBackend - write the graph whole to the other backend and use that one
 * from now on; the copy on the old backend stays as it is. Nothing may change
 * the graph meanwhile: the caller holds m_graphLock exclusively, or shared
 * with m_writeGate exclusive. For an online index `at` is where the binlog
 * listener stands (see MyVectorListenerPoint). kLater: not possible at this
 * point of the binlog, ask again at a later one. */
HNSWMemoryIndex::Switch HNSWMemoryIndex::switchBackend(bool to_innodb,
                                                       const MyVectorListenerPoint* at,
                                                       const std::string& path,
                                                       std::string* why) {
    auto fail = [&](const std::string& w) {
        *why = w;
        return Switch::kFailed;
    };
    if (isInnoDB() == to_innodb)
        return Switch::kDone;
    auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
    IndexStore* st = myvector_index_store();
    if (st == nullptr)
        return fail("storage=innodb needs the MyVector component (INSTALL COMPONENT), "
                    "not the plugin");
    if (!graphUsable() || disk == nullptr)
        return fail("the index is not loaded; load or build it first");
    if (m_isParallelBuild)
        return fail("the index is being built");
    /* A serial build too: the graph is not whole until it has ended, and a
     * move would save it as the index. */
    if (m_buildsRunning > 0)
        return fail("a build of this index is running on this server; try again when "
                    "it has ended");
    if (m_incrUpdates && at == nullptr)
        return fail("an online index changes storage only through the binlog listener");
    if (m_incrUpdates && !at->gtids_known)
        return fail("the binlog listener does not know which transactions precede its "
                    "position (see the server log)");
    finishCheckpointLocked();

    if (to_innodb) {
        if (m_incrUpdates && m_incrRefresh)
            return fail("online=Y can't be combined with track= for storage=innodb; use "
                        "one of them");
        std::string problem = st->checkServer();
        if (!problem.empty())
            return fail(problem);
        std::string gtids;
        if (m_incrUpdates) {
            /* The graph holds every row change before the listener's position
             * only if the index was already following the binlog there. */
            string file;
            size_t pos = 0;
            getLastUpdateCoordinates(file, pos);
            if (file == "zzzzzz.bin")
                return fail("the index has not been built");
            if (m_fileGap)
                return fail("the index was reloaded from its files while the binlog "
                            "listener was running and may lack changes; rebuild it or "
                            "restart the server first");
            if (isAfter(file, pos, at->file, at->pos)) {
                *why = "the binlog listener has not reached the index's position yet";
                return Switch::kLater;
            }
            gtids = at->applied.toString();
        } else {
            gtids = builtGtidsText();
        }
        m_innodb = true;
        if (!saveToStoreAs(gtids, /* from_file = */ true)) {
            m_innodb = false;
            return fail(storageError());
        }
        if (m_incrUpdates) {
            std::lock_guard<std::mutex> l(m_gtidMutex);
            m_baseGtids = at->applied;
            m_baseKnown = true;
        }
        m_awaitActive = true;
        MYVEC_LOG_INFO("Index %s: moved from its files to InnoDB (generation %llu).",
                       m_name.c_str(), m_storePos.generation);
        return Switch::kDone;
    }

    IndexStore::Info row;
    std::string err;
    if (!st->info(m_name, &row, &err))
        return fail(err);
    string oldFile;
    size_t oldPos = 0;
    getLastUpdateCoordinates(oldFile, oldPos);
    if (m_incrUpdates) {
        /* A file-backed index knows only a position: everything before it is
         * in the graph, everything after it is applied. That is true at the
         * listener's position once it has read every transaction the graph
         * was stored with. */
        MyVectorGtidSet base;
        {
            std::lock_guard<std::mutex> l(m_gtidMutex);
            if (!m_baseKnown)
                return fail("the index has not been built");
            base = m_baseGtids;
        }
        if (!at->applied.containsAll(base)) {
            *why = "the binlog listener has not yet read every transaction the index "
                   "includes";
            return Switch::kLater;
        }
        setLastUpdateCoordinates(at->file, at->pos);
    }
    m_innodb = false;
    const string filename = MyVectorIndexBase(path, m_name) + ".hnsw.index";
    string ck;
    getCheckPointString(ck);
    try {
        disk->setCheckPointId(ck);
        disk->setExportGen(row.state == IndexStore::RowState::None
                               ? ""
                               : std::to_string(row.generation));
        disk->saveIndex(filename);
    } catch (const std::exception& e) {
        m_innodb = true;
        disk->setExportGen("");
        setLastUpdateCoordinates(oldFile, oldPos);
        MYVEC_LOG_ERROR("Index %s: writing its files failed: %s", m_name.c_str(), e.what());
        return fail(std::string("writing the index files failed: ") + e.what());
    }
    m_isDirty = false;
    {
        std::lock_guard<std::mutex> l(m_gtidMutex);
        m_baseGtids.clear();
        m_baseKnown = false;
    }
    MYVEC_LOG_INFO("Index %s: moved from InnoDB to its files (%s).", m_name.c_str(),
                   ck.c_str());
    return Switch::kDone;
}

/* finishSwitch - the index is on its new backend and the column comment says
 * so: remove the copy on the old one. Same locks as switchBackend(). May be
 * repeated. "" or an error. */
std::string HNSWMemoryIndex::finishSwitch(bool to_innodb, const std::string& path) {
    IndexStore* st = myvector_index_store();
    std::string err;
    if (st == nullptr)
        return "storage=innodb needs the MyVector component";
    if (to_innodb) {
        if (m_awaitActive && !st->activate(m_name, m_storePos.generation, &err))
            return err;
        m_awaitActive = false;
        removeFiles(path);
    } else {
        /* The files are written and synced, but a new file's name is durable
         * only once its directory is: without this a power failure after the
         * rows are dropped could leave neither copy. */
        err = myvector_sync_index_dir(path, m_name);
        if (!err.empty())
            return err;
        /* Replicated mode (4.11, step 3): the rows stay, readable, for the
         * followers to export; expireToFile() removes them. Rows from
         * standalone mode, which no other server has, go at once. */
        IndexStore::Info row;
        if (st->replicated()) {
            if (!st->info(m_name, &row, &err))
                return err;
            if (row.format == 2 && !row.writer)
                return "another server writes the stored index now";
        }
        /* (myvector_migration_retain_seconds = 0: no time at all.) */
        if (st->replicated() && row.format == 2 && g_migration_retain_seconds.load() > 0 &&
            (row.state == IndexStore::RowState::Active ||
             row.state == IndexStore::RowState::MigratingToFile)) {
            if (!st->beginToFile(m_name, row.generation, &err))
                return err;
        } else if (!st->drop(m_name, &err)) {
            return err;
        }
        m_storedOnce = false;
        m_storePos = IndexStore::Position();
        m_storeCleanup = true;
        m_needFullSave = false;
    }
    m_declaredInnodb = to_innodb;
    std::lock_guard<std::mutex> l(m_optionsMutex);
    /* Only storage= changed here. A comment that differs in anything else
     * (dim, M, ...) describes an index that has yet to be built, and must
     * still look different to the build that compares the two. */
    bool comment_innodb = false;
    MyVectorOptions seen(m_comment);
    if (myvector_parse_storage(seen.getOption("storage"), &comment_innodb) &&
        comment_innodb == to_innodb && seen.sameExcept(MyVectorOptions(m_options), "storage"))
        m_options = m_comment;
    return "";
}

std::string HNSWMemoryIndex::migrate(const std::string& target, const std::string& path) {
    bool to_innodb = false;
    if (target.empty() || !myvector_parse_storage(target, &to_innodb))
        return "unknown storage '" + target + "' (use 'innodb' or 'file')";
    {
        std::shared_lock<std::shared_mutex> g(m_graphLock);
        /* A switch names its new backend before the copy there is complete,
         * and takes it back if the save fails; it holds the write gate
         * exclusively meanwhile. Read the backend under the gate, so that
         * "already there" is never said of a move that may still fail. */
        bool there = false;
        {
            std::shared_lock<std::shared_mutex> gate(m_writeGate);
            there = isInnoDB() == to_innodb;
        }
        if (there) {
            /* Already there. A move the other way that a load left pending
             * is no longer wanted. */
            std::lock_guard<std::mutex> l(m_migMutex);
            if (m_mig.wanted && !m_mig.running && m_mig.to_innodb != to_innodb) {
                if (m_mig.outcome) {
                    m_mig.outcome->done = true;
                    m_mig.outcome->error = "a move to the other storage was asked for";
                    m_migCv.notify_all();
                }
                m_mig = Migration();
            }
            return "";
        }
        if (!m_incrUpdates) {
            std::unique_lock<std::shared_mutex> gate(m_writeGate);
            std::string why;
            return switchBackend(to_innodb, nullptr, path, &why) == Switch::kDone ? "" : why;
        }
    }
    MyVectorGtidSet seen;
    if (myvector_gtid_listener_state(&seen) == GtidListenerState::kNotRunning)
        return "the binlog listener is not running; an online index can change storage "
               "only while it is";
    std::unique_lock<std::mutex> l(m_migMutex);
    if (m_mig.running && m_mig.to_innodb != to_innodb)
        return std::string("a move to storage=") + (m_mig.to_innodb ? "innodb" : "file") +
               " is in progress; try again when it has finished";
    if (!m_mig.running && !(m_mig.wanted && m_mig.to_innodb == to_innodb)) {
        if (m_mig.wanted && m_mig.outcome) {  // its callers are told, not left waiting
            m_mig.outcome->done = true;
            m_mig.outcome->error = "a move to the other storage was asked for";
            m_migCv.notify_all();
        }
        m_mig = Migration();
        m_mig.wanted = true;
        m_mig.to_innodb = to_innodb;
        m_mig.waiting = "waiting for the binlog listener";
    }
    m_mig.done = false;
    m_mig.abandoned = false;  // wanted again
    m_mig.next_try = std::chrono::steady_clock::time_point();
    if (!m_mig.outcome)
        m_mig.outcome = std::make_shared<Migration::Outcome>();
    /* This caller's request: m_mig may be another one by the time it wakes. */
    const std::shared_ptr<Migration::Outcome> mine = m_mig.outcome;
    if (!m_migCv.wait_for(l, std::chrono::seconds(120), [&] { return mine->done; })) {
        /* An attempt is under way: wait for it, but only for it (not for a
         * later one). It may end without an answer (not possible at that
         * point of the binlog). */
        const unsigned seen = m_mig.attempt;
        m_migCv.wait(l, [&] {
            return mine->done ||
                   !(m_mig.outcome == mine && m_mig.running && m_mig.attempt == seen);
        });
        if (!mine->done) {
            std::string why = "waiting for the binlog listener";
            if (m_mig.outcome == mine) {
                why = m_mig.waiting;
                if (m_mig.running) {
                    /* A later attempt has started: it owns the request until
                     * it ends, and answers whoever else joined it. */
                    if (!m_mig.finish)
                        m_mig.abandoned = true;
                } else if (!m_mig.finish) {  // one a load left stays for the listener
                    m_mig = Migration();
                } else {
                    m_mig.outcome.reset();
                }
            }
            return "not possible yet: " + why + "; try again";
        }
    }
    return mine->error;
}

std::string HNSWMemoryIndex::migrateFinish(const std::string& target,
                                           const std::string& path) {
    bool to_innodb = false;
    if (target.empty() || !myvector_parse_storage(target, &to_innodb))
        return "unknown storage '" + target + "' (use 'innodb' or 'file')";
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::unique_lock<std::shared_mutex> gate(m_writeGate);
    if (isInnoDB() != to_innodb)
        return "the index is not on storage=" + target + " yet";
    if (m_declaredInnodb != to_innodb)
        return "the column comment does not say storage=" + target;
    /* The other copy is removed only next to a complete one on the target:
     * an index that was never loaded here is on neither as far as this
     * server knows (its backend is just what the comment says). */
    if (!graphUsable())
        return "the index is not loaded; call MYVECTOR_INDEX_MIGRATE";
    if (to_innodb) {
        if (!m_storedOnce)
            return "the index has no copy in InnoDB yet; call MYVECTOR_INDEX_MIGRATE";
    } else {
        std::string marker;
        if (!hnswlib::HierarchicalDiskNSW<FP32>::readExportGen(
                MyVectorIndexBase(path, m_name) + ".hnsw.index", &marker))
            return "the index has no complete files yet; call MYVECTOR_INDEX_MIGRATE";
    }
    finishCheckpointLocked();
    return finishSwitch(to_innodb, path);
}

bool HNSWMemoryIndex::migrationWanted() {
    std::lock_guard<std::mutex> l(m_migMutex);
    const auto now = std::chrono::steady_clock::now();
    if (m_exportGen != 0 && now >= m_exportNext)
        return true;
    return m_mig.wanted && !m_mig.running && now >= m_mig.next_try;
}

/* followExportOnline - on the binlog listener's thread, between two
 * transactions and with nothing queued. A follower's online index, caught up
 * from this server's binary log (4.10, Phase 2c), holds its base set and
 * every transaction the listener has read since its stream started. Once the
 * listener has read every transaction of the base set too, the graph is
 * exactly the row changes before the listener's position, which is what a
 * file-backed index says of itself: it is written to this server's files
 * with that position and is a file-backed online index from then on.
 * Nothing is written to the tables. */
void HNSWMemoryIndex::followExportOnline(const MyVectorListenerPoint& at,
                                         const std::string& path) {
    unsigned long long gen = 0, seq = 0;
    {
        std::lock_guard<std::mutex> l(m_migMutex);
        if (m_exportGen == 0 || std::chrono::steady_clock::now() < m_exportNext)
            return;
        gen = m_exportGen;
        seq = m_exportSeq;
    }
    auto later = [&](const std::string& why, int seconds) {
        std::lock_guard<std::mutex> l(m_migMutex);
        if (m_exportGen != gen)
            return;
        m_exportWaiting = why;
        if (seconds > 0)
            m_exportNext = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    };
    auto withdraw = [&]() {
        std::lock_guard<std::mutex> l(m_migMutex);
        if (m_exportGen == gen) {
            m_exportGen = 0;
            m_exportWaiting.clear();
        }
    };
    const string filename = MyVectorIndexBase(path, m_name) + ".hnsw.index";
    const auto started = std::chrono::steady_clock::now();
    unsigned long long epoch = 0;
    string oldFile;
    size_t oldPos = 0;
    {
        /* Shared: searches go on. The gate: no worker is inside a change
         * (none is queued either). */
        std::shared_lock<std::shared_mutex> g(m_graphLock);
        std::unique_lock<std::shared_mutex> gate(m_writeGate);
        auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
        /* Asked for another graph than the one that is here now (reloaded,
         * taken over, built, the column names InnoDB again): the follower
         * thread asks again if it still applies. */
        if (!m_follower || !m_innodb || !m_incrUpdates || m_declaredInnodb ||
            disk == nullptr || !graphUsable() || m_storePos.generation != gen ||
            m_storePos.ckpt_seq != seq) {
            withdraw();
            return;
        }
        if (m_buildsRunning > 0 || m_isParallelBuild)
            return later("a build of the index is running here", 0);
        MyVectorGtidSet base;
        {
            std::lock_guard<std::mutex> l(m_gtidMutex);
            if (!m_baseKnown || m_catchupPending)
                return later("waiting for the binlog listener to start again for it", 0);
            base = m_baseGtids;
        }
        if (!at.gtids_known)
            return later("the binlog listener does not know which transactions precede "
                         "its position (see the server log); if that stays, build the "
                         "index here with MYVECTOR_INDEX_BUILD", 10);
        /* Also while the listener reads again what it had read: until it is
         * back where it was, an index that goes by position is given none
         * of those row changes, and this one would lose the ones it lacks. */
        if (at.replaying || !at.applied.containsAll(base))
            return later("the binlog listener has not yet read every transaction the "
                         "index includes", 0);
        epoch = m_graphEpoch;
        getLastUpdateCoordinates(oldFile, oldPos);
        const std::string before = disk->getExportGen();
        setLastUpdateCoordinates(at.file, at.pos);
        std::string failed;
        /* The checkpoint id of an online index is its position. */
        string ck;
        getCheckPointString(ck);
        try {
            disk->setCheckPointId(ck);
            disk->setExportGen(std::to_string(gen));
            disk->saveIndex(filename);
        } catch (const std::exception& e) {
            failed = std::string("writing the index files failed: ") + e.what();
        }
        /* As finishSwitch(). */
        if (failed.empty())
            failed = myvector_sync_index_dir(path, m_name);
        if (!failed.empty()) {
            disk->setExportGen(before);
            setLastUpdateCoordinates(oldFile, oldPos);
            MYVEC_LOG_ERROR("Index %s: %s; still answering from the copy its writer keeps "
                            "in InnoDB, trying again.",
                            m_name.c_str(), failed.c_str());
            return later("failed (" + failed + "), trying again", 10);
        }
    }
    /* The listener is here, so no row change is read, queued or applied
     * between the save and this. */
    std::unique_lock<std::shared_mutex> g(m_graphLock);
    if (m_graphEpoch != epoch || m_buildsRunning > 0 || !m_follower || m_declaredInnodb ||
        m_storePos.generation != gen || m_storePos.ckpt_seq != seq) {
        /* The row's time ended while the files were written, and the
         * follower thread unloaded the graph (kUnload in followStored(),
         * which leaves a file index with nothing loaded): the files are
         * complete, hold that graph and are this server's index now. Loaded
         * here, as a restart or MYVECTOR_INDEX_LOAD would; left unloaded,
         * the index would not answer until one of those. Only if it was
         * unloaded for the generation that was written: the tombstone of a
         * later one makes these files older than the index, and a load
         * refuses them (4.11). */
        std::string marker;
        const bool unloaded =
            m_alg_hnsw == nullptr && !m_innodb && !m_follower && !m_declaredInnodb &&
            m_buildsRunning == 0 && m_unloadGen == gen &&
            hnswlib::HierarchicalDiskNSW<FP32>::readExportGen(filename, &marker) &&
            marker == std::to_string(gen);
        if (!unloaded || !loadFromFiles(path, true)) {
            /* As followExport(): what was written is not the graph that is
             * here. */
            if (m_innodb && m_buildsRunning == 0) {
                removeFiles(path);
                setLastUpdateCoordinates(oldFile, oldPos);
            }
            withdraw();
            return;
        }
        /* Nothing was read from the binlog since the files were written. */
        m_fileGap = false;
        setStorageError("");
    }
    const std::string writer = m_writerUuid;
    m_innodb = false;
    m_follower = false;
    m_followWhole = false;
    m_fileGap = false;
    m_awaitActive = false;
    m_storedOnce = false;
    m_storePos = IndexStore::Position();
    m_needFullSave = false;
    m_isDirty = false;
    m_graphEpoch = nextGraphEpoch();
    catchupStop("");  // it goes by position from here on
    cancelMigration();
    withdraw();
    {
        std::lock_guard<std::mutex> l(m_optionsMutex);
        bool comment_innodb = true;
        MyVectorOptions seen(m_comment);
        if (myvector_parse_storage(seen.getOption("storage"), &comment_innodb) &&
            !comment_innodb && seen.sameExcept(MyVectorOptions(m_options), "storage"))
            m_options = m_comment;
    }
    {
        std::lock_guard<std::mutex> l(m_followMutex);
        m_followError.clear();
    }
    MYVEC_LOG_INFO("Index %s: its writer %s moved it to files; this server wrote the "
                   "index, with the changes since from its own binary log, to its own "
                   "files (generation %llu, %s %lu, %lld ms) and no longer follows. "
                   "Rows: %lu.",
                   m_name.c_str(), writer.c_str(), gen, at.file.c_str(),
                   (unsigned long)at.pos,
                   (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - started).count(),
                   (unsigned long)m_n_rows);
}

/* serveMigration - on the binlog listener's thread, at a safe point. */
void HNSWMemoryIndex::serveMigration(const MyVectorListenerPoint& at,
                                     const std::string& path) {
    followExportOnline(at, path);  // a follower's own move to files, if asked for
    /* The request is claimed, served and answered under the graph lock: a
     * load, build or drop (exclusive) cancels it either before the claim or
     * after the answer, never between, so the answer is always about the
     * graph that was asked about. Lock order: m_graphLock, then m_migMutex. */
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::unique_lock<std::shared_mutex> gate(m_writeGate);
    bool to_innodb = false, finish = false;
    {
        std::lock_guard<std::mutex> l(m_migMutex);
        if (!m_mig.wanted || m_mig.running ||
            std::chrono::steady_clock::now() < m_mig.next_try)
            return;
        m_mig.running = true;
        m_mig.attempt++;
        to_innodb = m_mig.to_innodb;
        finish = m_mig.finish;
    }
    Switch r;
    std::string why;
    r = switchBackend(to_innodb, &at, path, &why);
    if (r == Switch::kDone && finish && m_declaredInnodb == to_innodb) {
        why = finishSwitch(to_innodb, path);
        if (!why.empty())
            r = Switch::kFailed;
    }
    std::lock_guard<std::mutex> l(m_migMutex);
    m_mig.running = false;
    if (r == Switch::kLater) {
        m_mig.waiting = why;
        if (m_mig.abandoned) {
            if (m_mig.outcome) {  // a caller that joined after the first gave up
                m_mig.outcome->done = true;
                m_mig.outcome->error = "not possible yet: " + why + "; try again";
            }
            m_mig = Migration();
        }
        m_migCv.notify_all();  // a caller waiting for this attempt only
        return;
    }
    if (r == Switch::kFailed && finish) {
        /* Nobody is waiting for this one: keep trying, and say why once. */
        if (m_mig.waiting != "failed (" + why + "), trying again")
            MYVEC_LOG_ERROR("Index %s: could not be moved to storage=%s (%s); trying "
                            "again every 30 s.",
                            m_name.c_str(), to_innodb ? "innodb" : "file", why.c_str());
        m_mig.waiting = "failed (" + why + "), trying again";
        m_mig.next_try = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        /* The request stays; a caller of migrate() that joined it gets this
         * attempt's answer. */
        if (m_mig.outcome) {
            m_mig.outcome->done = true;
            m_mig.outcome->error = why;
            m_mig.outcome.reset();
        }
        m_migCv.notify_all();
        return;
    }
    m_mig.wanted = false;
    m_mig.done = true;
    m_mig.error = (r == Switch::kDone ? "" : why);
    if (m_mig.outcome) {
        m_mig.outcome->done = true;
        m_mig.outcome->error = m_mig.error;
    }
    m_migCv.notify_all();
}

/* ---- online + storage=innodb: following the binlog by GTID (Phase 1b) ---- */

bool HNSWMemoryIndex::setBaseGtids(const std::string& text) {
    MyVectorGtidSet set;
    if (!set.parse(text))
        return false;
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::unique_lock<std::shared_mutex> gate(m_writeGate);
    /* A checkpoint that is still being written ends by setting the base set
     * to what it stored: it must not do that after this (two builds of one
     * index can interleave). */
    finishCheckpointLocked();
    std::lock_guard<std::mutex> l(m_gtidMutex);
    m_baseGtids = set;
    m_baseKnown = true;
    return true;
}

void HNSWMemoryIndex::setBuiltGtids(const std::string& text) {
    MyVectorGtidSet set;
    bool known = !text.empty() && set.parse(text) && !set.empty();
    std::lock_guard<std::mutex> l(m_gtidMutex);
    m_builtKnown = known;
    if (known)
        m_builtGtids = std::move(set);
    else
        m_builtGtids.clear();
}

bool HNSWMemoryIndex::getBuiltGtids(MyVectorGtidSet* out) {
    std::lock_guard<std::mutex> l(m_gtidMutex);
    if (!m_builtKnown)
        return false;
    *out = m_builtGtids;
    return true;
}

std::string HNSWMemoryIndex::builtGtidsText() {
    std::lock_guard<std::mutex> l(m_gtidMutex);
    return m_builtKnown ? m_builtGtids.toString() : std::string();
}

bool HNSWMemoryIndex::getBaseGtids(MyVectorGtidSet* out) {
    std::lock_guard<std::mutex> l(m_gtidMutex);
    if (!m_baseKnown)
        return false;
    *out = m_baseGtids;
    return true;
}

/* skipsGtid - true if a row change of this transaction must not be applied:
 * the graph already includes it, or includes nobody-knows-what (not built).
 * A change with no usable GTID is applied: applying one twice is harmless
 * (the last change of a key wins), losing one is not. */
bool HNSWMemoryIndex::skipsGtid(const MyVectorGtid* gtid) {
    if (!usesGtids())
        return false;
    std::lock_guard<std::mutex> l(m_gtidMutex);
    /* A follower whose graph has a new base set applies nothing until the
     * listener has started its stream again for it: what is read before
     * that comes by again, in order. */
    if (!m_baseKnown || m_catchupPending)
        return true;
    return gtid != nullptr && gtid->valid() && m_baseGtids.contains(*gtid);
}

bool HNSWMemoryIndex::onlineInsert(const MyVectorGtid* gtid, VectorPtr vec, int dim,
                                   KeyTypeInteger id) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::shared_lock<std::shared_mutex> gate(m_writeGate);
    if (skipsGtid(gtid))
        return true;
    return insertVectorLocked(vec, dim, id);
}

bool HNSWMemoryIndex::onlineDelete(const MyVectorGtid* gtid, KeyTypeInteger id) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    std::shared_lock<std::shared_mutex> gate(m_writeGate);
    if (skipsGtid(gtid))
        return true;
    return deleteVectorLocked(id);
}

/* ---- catch-up in memory on a follower (RFC-005 4.10, Phase 2c) ---- */

/* catchupFrom - the graph is its writer's checkpoint, which includes the
 * transactions in gtids: the row changes of all others are applied from here
 * on. m_graphLock held exclusively. */
void HNSWMemoryIndex::catchupFrom(const std::string& gtids) {
    MyVectorGtidSet base;
    const bool ok = usesGtids() && base.parse(gtids);
    std::lock_guard<std::mutex> l(m_gtidMutex);
    m_baseGtids = ok ? base : MyVectorGtidSet();
    m_baseKnown = ok;
    m_catchupPending = ok;
    m_catchupPaused = false;
    m_catchupOff = ok || !usesGtids() ? "" : "its checkpoint has an unreadable GTID set";
}

/* catchupStop - nothing is applied to the graph any more. m_graphLock held
 * exclusively. */
void HNSWMemoryIndex::catchupStop(const std::string& why) {
    std::lock_guard<std::mutex> l(m_gtidMutex);
    m_baseKnown = false;
    m_catchupPending = false;
    m_catchupPaused = false;
    m_catchupOff = why;
}

/* followPause - before a checkpoint is read to be applied: stop applying row
 * changes, and say which nodes of the checkpoint the graph is at were changed
 * here since (*local). Only the follower thread applies a checkpoint, so the
 * lists stay as they are until it has. False, with nothing changed, if the
 * graph is not the one the caller looked at (epoch): it has its own base set
 * and is not this checkpoint's to pause. */
bool HNSWMemoryIndex::followPause(IndexStore::Delta* local, unsigned long long epoch) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    if (m_graphEpoch != epoch)
        return false;
    std::unique_lock<std::shared_mutex> gate(m_writeGate);  // no change is half applied
    auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
    if (disk == nullptr || !m_follower)
        return true;
    {
        std::lock_guard<std::mutex> l(m_gtidMutex);
        if (m_baseKnown) {
            m_baseKnown = false;
            m_catchupPaused = true;
        }
        m_catchupPending = false;
    }
    std::set<hnswlib::tableint> full, level0, uppers;
    disk->dirtyNodes(full, level0, uppers);
    level0.insert(full.begin(), full.end());
    uppers.insert(full.begin(), full.end());
    /* Nodes from m_followNodes on were added here: they have no stored row,
     * and are dropped when the checkpoint is applied. */
    for (hnswlib::tableint node : full)
        if (node < m_followNodes)
            local->vector_nodes.push_back(node);
    for (hnswlib::tableint node : level0)
        if (node < m_followNodes)
            local->link_nodes.push_back(node);
    for (hnswlib::tableint node : uppers)
        if (node < m_followNodes && disk->element_levels_[node] > 0)
            local->upper_nodes.push_back(node);
    return true;
}

/* catchupWanted - a follower's graph has a new base set, and the listener
 * has not started its stream again for it. */
bool HNSWMemoryIndex::catchupWanted() {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    if (!m_follower || !graphUsable() || !usesGtids())
        return false;
    std::lock_guard<std::mutex> l(m_gtidMutex);
    return m_baseKnown && m_catchupPending;
}

/* catchupPoint - the listener is about to choose where its stream starts
 * (again). Its queue is empty. applied: the transactions it has read so far,
 * or nullptr at its first start. An index that waits for this keeps its base
 * set, and the start is chosen for it (true). Every other follower has
 * applied the row changes of those transactions: its base set takes them in,
 * so that it skips them if the stream starts before them.
 *
 * So has an index this server writes. A checkpoint of it that is still being
 * written would put an older set in place when it is published, and the
 * index would then apply some of what is read again but not all of it:
 * the checkpoint is finished first. */
bool HNSWMemoryIndex::catchupPoint(const MyVectorGtidSet* applied) {
    if (!usesGtids())
        return false;
    if (!m_follower.load()) {
        /* At the listener's first start there is nothing to do for an index
         * this server writes, and no lock is taken. The exclusive lock is
         * for a stream restart only, which a server without a follower's
         * index never has. */
        if (applied == nullptr)
            return false;
        std::unique_lock<std::shared_mutex> g(m_graphLock);
        if (!m_follower) {
            finishCheckpointLocked();
            std::lock_guard<std::mutex> l(m_gtidMutex);
            if (m_baseKnown)
                m_baseGtids.unionWith(*applied);
            return false;
        }
        // a follower since the check: as below
    }
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    if (!m_follower || !usesGtids())
        return false;
    std::unique_lock<std::shared_mutex> gate(m_writeGate);
    std::lock_guard<std::mutex> l(m_gtidMutex);
    if (!m_baseKnown)
        return false;
    if (m_catchupPending) {
        m_catchupPending = false;
        return true;
    }
    if (applied != nullptr)
        m_baseGtids.unionWith(*applied);
    return false;
}

/* checkpointGtids - RFC-005 4.4. Called by the binlog listener between two
 * transactions with its queue empty, so the graph is exactly its base set
 * plus `applied`. Writes the chunks holding changed nodes (or the whole graph,
 * if the build's save never succeeded) and makes base + applied the new base
 * set; with nothing changed only the stored set moves forward. */
bool HNSWMemoryIndex::checkpointGtids(const MyVectorGtidSet& applied, bool own_only) {
    std::shared_lock<std::shared_mutex> g(m_graphLock);
    if (!usesGtids() || m_follower)
        return true;  // a follower's rows are its writer's (4.10)
    /* Kept until a checkpoint that includes those transactions is taken: a
     * round can end early below (the previous checkpoint still being
     * written, a build, a migration). */
    if (!own_only)
        m_userChangePending = true;
    IndexStore* st = myvector_index_store();
    auto* disk = dynamic_cast<hnswlib::HierarchicalDiskNSW<FP32>*>(m_alg_hnsw);
    if (st == nullptr || disk == nullptr)
        return true;  // not loaded: nothing to write
    std::unique_lock<std::shared_mutex> gate(m_writeGate);
    auto paused = std::chrono::steady_clock::now();
    auto ms_since = [](std::chrono::steady_clock::time_point t) {
        return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t).count();
    };
    if (m_ckptInFlight)
        return true;  // the previous one is still being written: next interval
    finishCheckpointLocked();
    if (m_awaitActive)
        return true;  // 4.11: the row is not 'active' until the migration ends
    if (m_isParallelBuild)
        return true;  // a build holds rows it has not added yet; its save follows
    MyVectorGtidSet base;
    {
        std::lock_guard<std::mutex> l(m_gtidMutex);
        if (!m_baseKnown)
            return true;  // never built, or a build is running
        base = m_baseGtids;
    }
    MyVectorGtidSet next = base;
    next.unionWith(applied);

    if (m_graphFailed) {
        /* As saveIndex(): a graph an insert left inconsistent is never stored. */
        checkpointFailed("an insert failed part-way; rebuild the index with "
                         "MYVECTOR_INDEX_BUILD");
        return false;
    }
    if (m_needFullSave || !m_storedOnce) {
        if (!saveToStoreAs(next.toString())) {
            checkpointFailed(storageError());
            return false;
        }
        checkpointWorks();
        std::lock_guard<std::mutex> l(m_gtidMutex);
        m_baseGtids = next;
        return true;
    }

    auto snap = std::make_shared<CheckpointSnapshot>();
    disk->dirtyNodes(snap->full, snap->level0, snap->uppers);
    IndexStore::Delta& delta = snap->delta;
    {
        /* A whole node: its vector and label, its level-0 links and, if it has
         * upper levels, those too (the store skips nodes without any). */
        std::set<size_t> links(snap->level0.begin(), snap->level0.end());
        std::set<size_t> uppers(snap->uppers.begin(), snap->uppers.end());
        links.insert(snap->full.begin(), snap->full.end());
        uppers.insert(snap->full.begin(), snap->full.end());
        delta.vector_nodes.assign(snap->full.begin(), snap->full.end());
        delta.link_nodes.assign(links.begin(), links.end());
        delta.upper_nodes.assign(uppers.begin(), uppers.end());
    }
    if (delta.empty() && next == base)
        return true;  // nothing happened since the last checkpoint
    IndexStore::GraphSource live = storeSource(disk);
    live.gtids = next.toString();
    /* Replicated mode: the checkpoints' own rows are transactions too. If
     * nothing else happened since the last checkpoint, the stored set moves
     * forward on this server only; logged, that update would be the next
     * checkpoint's reason to write another, on an idle server for ever. */
    live.unlogged = !m_userChangePending.load() && delta.empty();
    m_userChangePending = false;  // checkpointFailed() sets it again

    /* Copy, then write (RFC-005 4.4): if what changed fits in the buffer, copy
     * the chunks holding it here, under the gate, and let a thread write the
     * copy while online updates continue. The copy, the dirty sets taken and
     * `next` describe the same instant. */
    const size_t n = live.node_count;
    const size_t vec_nodes = m_storePos.vec_chunk_nodes, lnk_nodes = m_storePos.lnk_chunk_nodes;
    const size_t limit = g_checkpoint_buffer_bytes.load();
    std::set<size_t> vchunks, lchunks;
    size_t need = live.header.size();
    bool can_copy = limit > 0 && vec_nodes > 0 && lnk_nodes > 0;
    bool no_memory = false;
    if (can_copy) {
        for (size_t node : delta.vector_nodes)
            if (node < n)
                vchunks.insert(node / vec_nodes);
        for (size_t node : delta.link_nodes)
            if (node < n)
                lchunks.insert(node / lnk_nodes);
        /* What the copy will hold: whole chunks (the last one of the graph
         * only the records it has) and the upper rows, which are read here
         * so that the limit covers them too. */
        for (size_t k : vchunks)
            need += std::min(vec_nodes, n - k * vec_nodes) * live.vector_record;
        for (size_t k : lchunks)
            need += std::min(lnk_nodes, n - k * lnk_nodes) * live.link_record;
        try {
            for (size_t node : delta.upper_nodes) {
                if (node >= n || need > limit)
                    continue;
                std::string d = live.upper(node);
                if (d.empty())
                    continue;
                need += d.size();
                snap->upper[node] = std::move(d);
            }
        } catch (const std::bad_alloc&) {
            no_memory = true;
        }
        can_copy = !no_memory && need <= limit;
        if (!can_copy)
            snap->upper.clear();
    }
    if (can_copy) {
        /* The copy can be hundreds of megabytes. If the memory is not there,
         * write with the pause held instead of failing the listener. */
        try {
            for (size_t k : vchunks) {
                size_t first = k * vec_nodes;
                snap->vectors[first] = live.vectors(first, std::min(vec_nodes, n - first));
            }
            for (size_t k : lchunks) {
                size_t first = k * lnk_nodes;
                snap->links[first] = live.links(first, std::min(lnk_nodes, n - first));
            }
        } catch (const std::bad_alloc&) {
            snap->vectors.clear();
            snap->links.clear();
            snap->upper.clear();
            can_copy = false;
            no_memory = true;
        }
    }
    if (no_memory)
        MYVEC_LOG_WARN("Index %s: no memory to copy this checkpoint's changes (%zu "
                       "bytes); online updates wait while it is written.",
                       m_name.c_str(), need);
    if (can_copy) {
        snap->bytes = need;
        snap->next = next;
        snap->src = live;
        CheckpointSnapshot* raw = snap.get();  // the closures live inside *snap
        snap->src.vectors = [raw](size_t first, size_t) {
            auto it = raw->vectors.find(first);
            return it == raw->vectors.end() ? std::string() : it->second;
        };
        snap->src.links = [raw](size_t first, size_t) {
            auto it = raw->links.find(first);
            return it == raw->links.end() ? std::string() : it->second;
        };
        snap->src.upper = [raw](size_t node) {
            auto it = raw->upper.find(node);
            return it == raw->upper.end() ? std::string() : it->second;
        };
        /* Changes from here on belong to the next checkpoint. */
        disk->clearFlushList();
        m_isDirty = false;
        snap->paused_ms = ms_since(paused);
        m_ckptInFlight = true;
        try {
            m_ckptThread = std::thread([this, snap, disk]() { writeCheckpoint(snap, disk); });
        } catch (const std::exception& ex) {
            m_ckptInFlight = false;
            giveBackCheckpoint(*snap, disk);
            checkpointFailed(std::string("could not start the checkpoint thread: ") +
                             ex.what());
            return false;
        }
        return true;
    }

    /* Too large to copy (or copying is off): write with the pause held. */
    if (!no_memory && limit > 0 && vec_nodes > 0 && lnk_nodes > 0 && need > limit)
        MYVEC_LOG_INFO("Index %s: this checkpoint's changes (%zu bytes) do not fit in "
                       "myvector_checkpoint_buffer_bytes (%zu); online updates wait "
                       "while it is written.",
                       m_name.c_str(), need, limit);
    std::string err;
    IndexStore::Position pos = m_storePos;
    if (!st->checkpoint(m_name, live, delta, m_storeCleanup || pos.leftovers, &pos, &err)) {
        m_storeCleanup = true;
        checkpointFailed(err);
        return false;
    }
    m_storePos = pos;
    m_storeCleanup = false;
    m_isDirty = false;
    disk->clearFlushList();
    checkpointWorks();
    {
        std::lock_guard<std::mutex> l(m_gtidMutex);
        m_baseGtids = std::move(next);
    }
    /* Online updates waited until here. */
    long long total = ms_since(paused);
    gate.unlock();
    if (!delta.empty())
        logCheckpoint(pos, delta, total, total);
    return true;
}

/* writeCheckpoint - the checkpoint thread: write a snapshot and publish it.
 * Holds no index lock. On failure the node ids it took go back into the dirty
 * lists, so the next checkpoint writes them (with whatever changed since). */
void HNSWMemoryIndex::writeCheckpoint(std::shared_ptr<CheckpointSnapshot> snap,
                                      hnswlib::HierarchicalDiskNSW<FP32>* disk) {
    auto started = std::chrono::steady_clock::now();
    std::string err;
    bool ok = false;
    IndexStore::Position pos = m_storePos;
    try {
        IndexStore* st = myvector_index_store();
        if (st == nullptr)
            err = "the MyVector component is stopping";
        else
            ok = st->checkpoint(m_name, snap->src, snap->delta,
                                m_storeCleanup || pos.leftovers, &pos, &err);
    } catch (const std::exception& ex) {
        err = ex.what();
    } catch (...) {
        err = "unexpected error";
    }
    if (ok) {
        /* Published: record it before anything that could fail. The set is
         * moved, not copied, so nothing is allocated here. */
        m_storePos = pos;
        m_storeCleanup = false;
        {
            std::lock_guard<std::mutex> l(m_gtidMutex);
            m_baseGtids = std::move(snap->next);
        }
        try {
            checkpointWorks();
            if (!snap->delta.empty())
                logCheckpoint(
                    pos, snap->delta,
                    snap->paused_ms +
                        (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started).count(),
                    snap->paused_ms);
        } catch (...) {
            // only the log line is lost
        }
    } else {
        m_storeCleanup = true;
        giveBackCheckpoint(*snap, disk);
        try {
            checkpointFailed(err);
        } catch (...) {
        }
    }
    m_ckptInFlight = false;
}

/* giveBackCheckpoint - a snapshot that was not stored: put the node ids it
 * took back into the dirty lists. Never throws. If the ids cannot be given
 * back, which nodes still have to be written is no longer known, so the next
 * checkpoint writes the whole graph. */
void HNSWMemoryIndex::giveBackCheckpoint(const CheckpointSnapshot& snap,
                                         hnswlib::HierarchicalDiskNSW<FP32>* disk) noexcept {
    m_isDirty = true;
    try {
        disk->restoreFlushLists(snap.full, snap.level0, snap.uppers);
    } catch (...) {
        m_needFullSave = true;
    }
}

/* What a checkpoint wrote and what changed, apart from how it is stored: the
 * nodes, and how many link groups they fall in at several group sizes (the
 * link rows a layout with that many nodes per row would have written). */
void HNSWMemoryIndex::logCheckpoint(const IndexStore::Position& pos,
                                    const IndexStore::Delta& delta, long long total_ms,
                                    long long paused_ms) {
    static const size_t kGroupSizes[] = {1, 16, 64, 256, 2048};
    size_t groups[5];
    for (size_t i = 0; i < 5; i++)
        groups[i] = myvector_count_groups(delta.link_nodes, kGroupSizes[i]);
    MYVEC_LOG_INFO("Index %s: checkpoint %llu written to InnoDB in %lld ms (online "
                   "updates paused %lld ms): %zu "
                   "vector chunks, %zu link chunks, %zu upper rows, %zu bytes. "
                   "Changed: %zu vector nodes, %zu link nodes in "
                   "%zu/%zu/%zu/%zu/%zu groups of 1/16/64/256/2048.",
                   m_name.c_str(), pos.ckpt_seq, total_ms, paused_ms, pos.vector_chunks,
                   pos.link_chunks, pos.upper_rows, pos.bytes, delta.vector_nodes.size(),
                   delta.link_nodes.size(), groups[0], groups[1], groups[2], groups[3],
                   groups[4]);
}

void HNSWMemoryIndex::checkpointFailed(const std::string& err) {
    m_userChangePending = true;  // what it was to record is still to be recorded
    setStorageError(err);
    if (err != m_lastCkptError) {
        MYVEC_LOG_ERROR("Index %s: checkpoint into InnoDB failed: %s. The index in "
                        "memory is unaffected; the checkpoint is retried.",
                        m_name.c_str(), err.c_str());
        m_lastCkptError = err;
    }
}

void HNSWMemoryIndex::checkpointWorks() {
    if (m_lastCkptError.empty())
        return;
    MYVEC_LOG_INFO("Index %s: checkpoints into InnoDB work again.", m_name.c_str());
    m_lastCkptError.clear();
}

/* finishCheckpoint - wait for a checkpoint that is being written (component
 * shutdown). */
void HNSWMemoryIndex::finishCheckpoint() {
    std::unique_lock<std::shared_mutex> g(m_graphLock);
    finishCheckpointLocked();
}

void HNSWMemoryIndex::markStale(const std::string& why, const MyVectorGtidSet& observed) {
    std::unique_lock<std::shared_mutex> g(m_graphLock);
    finishCheckpointLocked();
    {
        std::lock_guard<std::mutex> l(m_gtidMutex);
        if (!m_baseKnown || !(m_baseGtids == observed))
            return;  // rebuilt or reloaded since it was judged
    }
    if (m_follower) {
        /* The graph is its writer's checkpoint and stays; only the changes
         * after it can't be applied here. The next checkpoint is tried again. */
        catchupStop(why);
        g.unlock();
        if (why != m_catchupLogged) {
            MYVEC_LOG_WARN("Index %s: %s. The changes after its writer's last checkpoint "
                           "are not applied here; the index follows the checkpoints.",
                           m_name.c_str(), why.c_str());
            m_catchupLogged = why;
        }
        return;
    }
    delete m_alg_hnsw;
    delete m_space;
    m_alg_hnsw = nullptr;
    m_space = nullptr;
    {
        std::lock_guard<std::mutex> l(m_gtidMutex);
        m_baseGtids.clear();
        m_baseKnown = false;
    }
    setStorageError(why);
    MYVEC_LOG_ERROR("Index %s: %s. It is not loaded; rebuild it with MYVECTOR_INDEX_BUILD.",
                    m_name.c_str(), why.c_str());
}

AbstractVectorIndex* VectorIndexCollection::open(const string& name,
                                                 const string& options,
                                                 const string& useraction) {
    std::unique_lock<mutex> l(m_mutex);  // exclusive
    /* An old index of this name is still being retired (closeAndDrop waits for
     * its users, then deletes its files): opening now would let the new index
     * save files that cleanup then deletes. Wait for it to finish. */
    m_retired.wait(l, [&] { return m_retiring.count(name) == 0; });
    /* Another opener of the same name (e.g. a second BUILD that waited too)
     * may have got there first: use its index rather than overwrite the entry,
     * which would leave two objects writing the same files (#286 review). */
    auto existing = m_indexes.find(name);
    if (existing != m_indexes.end()) {
        existing->second->lockShared(); /* as get() does */
        return existing->second;
    }

    MYVEC_LOG_DEBUG("Opening new index %s %s %s",
                name.c_str(),
                options.c_str(),
                useraction.c_str());

    AbstractVectorIndex* hnewindex = nullptr;

    MyVectorOptions vopt(options);
    string itype = vopt.getOption("type");
    transform(itype.begin(), itype.end(), itype.begin(),
              [](unsigned char c) { return static_cast<char>(toupper(c)); });

    /* A missing or unknown type is an error, not a silent KNN index: a typo
     * such as type=hnws, or a comment the parser could not read (#158), used
     * to build brute-force KNN and report SUCCESS.
     */
    if (!isValidIndexType(itype)) {
        MYVEC_LOG_ERROR("MyVector %s index type '%s' for %s, options = %s",
                        itype.empty() ? "missing" : "unknown",
                        itype.c_str(),
                        name.c_str(),
                        options.c_str());
        return nullptr;
    }

    if (itype == "HNSW" || itype == "HNSW_BV") {
        hnewindex = new HNSWMemoryIndex(name, options);
    } else {
        hnewindex = new KNNIndex(name, options);
    }

    m_indexes[name] = hnewindex;
    hnewindex->lockShared(); /* acquire lock before returning, matching get() */

    return hnewindex;
}

AbstractVectorIndex* VectorIndexCollection::get(const string& name) {
    lock_guard<mutex> l(m_mutex);
    AbstractVectorIndex* hindex = nullptr;
    if (m_indexes.find(name) != m_indexes.end()) {
        hindex = m_indexes[name];
        hindex->lockShared(); /* acquire lock before returning from here */
    } else {
        MYVEC_LOG_ERROR("VectorIndexCollection::get() index not found %s",
                        name.c_str());
    }

    return hindex;
}

bool VectorIndexCollection::close(AbstractVectorIndex* hindex) {
    lock_guard<mutex> l(m_mutex);

    hindex->unlockShared(); /* taken when opening the index */

    hindex->lockExclusive(); /* wait for all readers to drain */
    hindex->closeIndex();
    m_indexes.erase(m_indexes.find(hindex->getName()));
    hindex->unlockExclusive();

    delete hindex; /* no other thread can hold shared lock */
    return true;
}

bool VectorIndexCollection::closeAndDrop(
    const string& name,
    const string& path,
    const std::function<bool(AbstractVectorIndex*)>& pred,
    bool skipIfBuilding,
    std::string* dropError,
    bool replaced) {
    AbstractVectorIndex* hindex = nullptr;
    {
        lock_guard<mutex> l(m_mutex);
        auto it = m_indexes.find(name);
        if (it == m_indexes.end())
            return false;
        hindex = it->second;
        /* A build working on this object (it reused it under a shared lock)
         * would finish and save into an index we are about to destroy. */
        if (skipIfBuilding && m_building.count(name))
            return false;
        if (pred) {
            /* Exclusive locks are taken only by close() (which holds m_mutex)
             * and below (after erase), so this shared lock can't block here. */
            hindex->lockShared();
            bool drop = pred(hindex);
            hindex->unlockShared();
            if (!drop)
                return false;
        }
        m_indexes.erase(it);  /// no new get() can return it; we own it now
        m_retiring.insert(name);  /// and no open() of the name until cleaned up
    }
    hindex->lockExclusive();  /// wait for threads already using it
    if (!hindex->dropIndex(path, replaced) && dropError)
        *dropError = hindex->storageError();
    hindex->closeIndex();
    hindex->unlockExclusive();
    delete hindex;
    {
        lock_guard<mutex> l(m_mutex);
        m_retiring.erase(name);
    }
    m_retired.notify_all();
    return true;
}

void VectorIndexCollection::beginBuild(const string& name) {
    lock_guard<mutex> l(m_mutex);
    m_building[name]++;
}

bool VectorIndexCollection::building(const string& name) {
    lock_guard<mutex> l(m_mutex);
    return m_building.count(name) != 0;
}

void VectorIndexCollection::endBuild(const string& name) {
    lock_guard<mutex> l(m_mutex);
    auto it = m_building.find(name);
    if (it != m_building.end() && --it->second <= 0)
        m_building.erase(it);
}

std::vector<string> VectorIndexCollection::names() {
    lock_guard<mutex> l(m_mutex);
    std::vector<string> out;
    out.reserve(m_indexes.size());
    for (const auto& e : m_indexes)
        out.push_back(e.first);
    return out;
}

bool VectorIndexCollection::has(const string& name) {
    lock_guard<mutex> l(m_mutex);
    return m_indexes.count(name) > 0;
}

/* FindEarliestBinlogFile() - Find the oldest binlog file from all
 * the "online" vector indexes checkpoint info.
 */
/* finishCheckpoints() - wait for every checkpoint that is being written. */
void VectorIndexCollection::finishCheckpoints() {
    std::vector<AbstractVectorIndex*> all;
    {
        lock_guard<mutex> l(m_mutex);
        for (auto& entry : m_indexes)
            all.push_back(entry.second);
    }
    for (AbstractVectorIndex* vi : all)
        vi->finishCheckpoint();
}

string VectorIndexCollection::FindEarliestBinlogFile() {
    string ret = "";
    for (auto entry : m_indexes) {
        string binlogfile;
        size_t binlogpos;
        if (entry.second->supportsIncrUpdates() && !entry.second->usesGtids()) {
            entry.second->getLastUpdateCoordinates(binlogfile, binlogpos);
            if (ret == "")
                ret = binlogfile;
            else if (binlogfile < ret)
                ret = binlogfile;
        }
    }
    if (ret == "zzzzzz.bin")
        ret = "";
    MYVEC_LOG_DEBUG("FindEarliestBinlogFile : %s.", ret.c_str());
    return ret;
}

/* FindEarliestCheckpoint() - The oldest binlog position up to which an
 * "online" vector index is saved on disk. Indexes that were never built
 * (sentinel "zzzzzz.bin") are skipped. Returns false if there is none.
 */
bool VectorIndexCollection::FindEarliestCheckpoint(string& binlogfile,
                                                   size_t& binlogpos) {
    lock_guard<mutex> l(m_mutex);
    bool found = false;
    for (auto& entry : m_indexes) {
        if (!entry.second->supportsIncrUpdates() || entry.second->usesGtids())
            continue;
        string file;
        size_t pos = 0;
        entry.second->getLastUpdateCoordinates(file, pos);
        if (file.empty() || file == "zzzzzz.bin")
            continue;
        if (!found || file < binlogfile ||
            (file == binlogfile && pos < binlogpos)) {
            binlogfile = file;
            binlogpos = pos;
            found = true;
        }
    }
    return found;
}

VectorIndexCollection g_indexes;

/* The MYVECTOR* Annotations supported by this plugin */
const string MYVECTOR_COLUMN_A = "MYVECTOR(";
const string MYVECTOR_IS_ANN_A = "MYVECTOR_IS_ANN(";
const string MYVECTOR_SEARCH_A = "MYVECTOR_SEARCH";
const string MYVECTOR_DEFAULT_INDEX_TYPE = "type=KNN";

const string MYVECTOR_IS_ANN_USAGE =
    "MYVECTOR_IS_ANN('<vector col>','<id col>','<search_vec>'[,'<options>'])";
const string MYVECTOR_SEARCH_USAGE =
    "MYVECTOR_SEARCH(baseTable,idColumn,vectorColumn,queryTable[,options])";

/* MySQL Column COMMENT max. length is 1024.e.g comment with all fields set :
 * MYVECTOR Column
 * |type=HNSW,dim=1536,size=1000000,M=64,ef=100,track=updatets,threads=8,dist=L2
 */
const size_t MYVECTOR_MAX_COLUMN_INFO_LEN = 128;

/* For v1, let us restrict to 4096. OpenAI has 3072 dimension embeddings
 * now in model :  text-embedding-3-large. Technically, there is no limitation
 * in the VARBINARY datatype. MySQL's VECTOR datatype supports max of 16383.
 */
#ifdef MYVECTOR_COMPONENT_BUILD
extern ulong myvector_max_vector_dim;  // defined in myvector_component_config.cc
#else
ulong myvector_max_vector_dim = 4096;
#endif

/* findUnquotedMyVectorColumn() - find the first *unquoted* occurrence of
 * MYVECTOR_COLUMN_A ("MYVECTOR(") in a SQL statement: scans left to right,
 * tracking single-quote ('...'), double-quote ("...") and backtick (`...`)
 * delimited regions -- doubling the quote char ('' / "" / ``) is the escape
 * form inside all three, and a backslash also escapes the next char inside
 * '...'/"..." per MySQL's default sql_mode -- and only matches outside all
 * of them.
 *
 * Without this, a literal "MYVECTOR(" typed inside a quoted string, e.g.
 * the documented `wordvec VARBINARY(200) COMMENT 'MYVECTOR(type=HNSW,...)'`
 * column form (README.md), is mistaken for the inline MYVECTOR(...) DDL
 * annotation and rewritten into invalid SQL (ERROR 1064). See issue #130.
 */
static size_t findUnquotedMyVectorColumn(const string& s) {
    char inQuote = '\0';  // '\0' = not inside a quoted region, else the opening quote char
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (inQuote) {
            if (c == '\\' && inQuote != '`' && i + 1 < s.size()) {
                i++;  // backslash-escaped char inside '...' / "..." -- skip it too
                continue;
            }
            if (c == inQuote) {
                if (i + 1 < s.size() && s[i + 1] == inQuote) {
                    i++;  // doubled quote char ('' / "" / ``) -- still inside the region
                    continue;
                }
                inQuote = '\0';  // end of quoted region
            }
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            inQuote = c;
            continue;
        }
        if (s.compare(i, MYVECTOR_COLUMN_A.length(), MYVECTOR_COLUMN_A) == 0)
            return i;
    }
    return string::npos;
}

/* rewriteMyVectorColumnDef() - rewrite the MYVECTOR(...) annotation in
 * CREATE TABLE & ALTER TABLE.
 */
bool rewriteMyVectorColumnDef(const string& query, string& newQuery,
                              string& error_msg) {
    // support multiple MYVECTOR(...) columns
    size_t pos;
    bool error = false;

    newQuery = query;
    while ((pos = findUnquotedMyVectorColumn(newQuery)) != string::npos) {
        size_t spos = pos + MYVECTOR_COLUMN_A.length();
        size_t epos = newQuery.find_first_of(')', pos);

        if (epos == string::npos) {
            error_msg = "MYVECTOR column terminating ) not found";
            MYVEC_LOG_ERROR("%s.", error_msg.c_str());
            error = true;
            break;
        }

        string colinfo = newQuery.substr(spos, (epos - spos));
        if (colinfo.length() > MYVECTOR_MAX_COLUMN_INFO_LEN) {
            error_msg = "MYVECTOR column info too long";
            MYVEC_LOG_ERROR("%s, length = %zu.", error_msg.c_str(),
                            colinfo.length());
            error = true;
            break;
        }

        MyVectorOptions vo(colinfo);

        if (!vo.isValid()) {
            error_msg = "MYVECTOR column options parse error";
            MYVEC_LOG_ERROR("%s, options=%s.", error_msg.c_str(),
                            colinfo.c_str());
            error = true;
            break;
        }

        string vtype = vo.getOption("type");
        if (vtype == "") {
            colinfo = MYVECTOR_DEFAULT_INDEX_TYPE + "," + colinfo;
            vtype = "KNN";
            vo.setOption("type", vtype);
        } else {
            transform(vtype.begin(), vtype.end(), vtype.begin(),
                      [](unsigned char c) { return static_cast<char>(toupper(c)); });
            if (!isValidIndexType(vtype)) {
                error_msg = "MYVECTOR column type invalid: " + vo.getOption("type") +
                            " (use KNN, HNSW or HNSW_BV)";
                MYVEC_LOG_ERROR("%s.", error_msg.c_str());
                error = true;
                break;
            }
        }

        if (vo.getOption("dim") == "") {
            error_msg = "MYVECTOR column dimension not defined";
            MYVEC_LOG_ERROR("%s.", error_msg.c_str());
            error = true;
            break;
        }

        bool addTrackingColumn = false;
        string trackingColumn;
        if (vo.getOption("track").length()) {
            addTrackingColumn = true;
            trackingColumn = vo.getOption("track");
        }

        bool dimValid = true;
        int dim = vo.getIntOption("dim", 0, &dimValid);

        if (!dimValid || dim <= 1 || (ulong)dim > myvector_max_vector_dim) {
            error_msg =
                "MYVECTOR column dimension incorrect " + to_string(dim);
            MYVEC_LOG_ERROR("%s.", error_msg.c_str());
            error = true;
            break;
        }

        /* dist must be a metric this index type acts on (#381). The lists
         * are in MyVectorDistValuesForType(); the value is matched in any
         * case, as the index implementations match it. A value the type
         * does not know (dist=IP on HNSW, dist=Angular on KNN, anything but
         * Hamming on HNSW_BV) used to pass here when another type knew it,
         * and the index was then built with L2 (HNSW_BV: Hamming) with
         * at most a line in the error log. */
        string distOpt = vo.getOption("dist");
        if (distOpt.length() && !MyVectorDistSupported(vtype, distOpt)) {
            /* The message goes into SIGNAL ... MESSAGE_TEXT (128 chars). */
            if (distOpt.length() > 20)
                distOpt = distOpt.substr(0, 20) + "...";
            error_msg = "MYVECTOR column dist option invalid: " + distOpt +
                        " (type=" + vtype + " accepts " +
                        MyVectorDistValuesText(vtype) + ")";
            MYVEC_LOG_ERROR("%s.", error_msg.c_str());
            error = true;
            break;
        }

        size_t varblength = 0;
        if (vtype != "HNSW_BV")
            varblength = MyVectorStorageLength(dim);
        else
            varblength = MyVectorBVStorageLength(dim);  // binary vector

        /* VECTOR(dim) on MySQL 9.0 and later, VARBINARY before; a bit-vector
         * column (HNSW_BV) is VARBINARY on every version (#397): see
         * MyVectorColumnSqlType(). */
#if MYSQL_VERSION_ID >= 90000
        const bool nativeVector = true;
#else
        const bool nativeVector = false;
#endif
        string newColumn =
            MyVectorColumnSqlType(vtype, dim, varblength, nativeVector) +
            " COMMENT 'MYVECTOR Column |" + colinfo + "'";

        if (addTrackingColumn) {
            newColumn =
                newColumn + ", " + trackingColumn +
                " TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE "
                "CURRENT_TIMESTAMP";
        }
        newQuery =
            newQuery.substr(0, pos) + newColumn + newQuery.substr(epos + 1);
    }  // while

    MYVEC_LOG_INFO("MYVECTOR column rewrite \n%s.", newQuery.c_str());
    return error;
}

/* rewriteMyVectorIsANN() - rewrite the "WHERE MYVECTOR_IS_ANN(...)" annotation
 */
bool rewriteMyVectorIsANN(const string& query, string& newQuery) {
    size_t pos;
    bool error = false;

    newQuery = query;
    while ((pos = newQuery.find(MYVECTOR_IS_ANN_A)) != string::npos) {
        size_t spos = pos + MYVECTOR_IS_ANN_A.length();
        size_t epos = spos + 1;
        int ob = 1;
        /* We can have nested () in MYVECTOR_IS_ANN
         * e.g MYVECTOR_IS_ANN(a,b,myvector_construct(...))
         */
        while (epos < newQuery.length()) {
            if (newQuery[epos] == '(')
                ob++;
            if (newQuery[epos] == ')') {
                ob--;
                if (!ob)
                    break;  /// done
            }
            epos++;
        }

        if (ob) {
            error = true;
            break;
        }

        string strparams = newQuery.substr(spos, (epos - spos));

        // Top-level comma positions in the arg list (commas inside
        // parens/brackets/quotes are ignored). A single cheap scan drives arg
        // validation, the id-column arg, and the bare-k conversion below. This
        // replaces an earlier split() that ran a std::regex over the ENTIRE
        // query-vector literal (~0.5 ms/query at 784-d — the dominant fixed
        // ANN-query overhead); deriving everything from this one scan is ~32x
        // faster and byte-identical for well-formed queries.
        vector<size_t> top_commas;
        {
            int depth = 0;
            bool in_sq = false, in_dq = false;
            for (size_t ci = 0; ci < strparams.size(); ++ci) {
                char ch = strparams[ci];
                if (!in_sq && !in_dq) {
                    if (ch == '(' || ch == '[') ++depth;
                    else if (ch == ')' || ch == ']') --depth;
                    else if (ch == '\'') in_sq = true;
                    else if (ch == '"') in_dq = true;
                    else if (ch == ',' && depth == 0) top_commas.push_back(ci);
                } else if (in_sq && ch == '\'') in_sq = false;
                else if (in_dq && ch == '"') in_dq = false;
            }
        }

        // Need at least 3 top-level args (vector column, id column, query
        // vector), i.e. >= 2 top-level commas.
        if (top_commas.size() < 2) {
            error = true;
            break;
        }

        // The id column is the 2nd arg (between the 1st and 2nd top-level
        // commas). Extract it now, before the bare-k conversion below edits
        // strparams (that only touches the region after the 3rd comma, so these
        // offsets stay valid). lrtrim matches the previous split()+lrtrim path.
        string idcolexpr = lrtrim(strparams.substr(
            top_commas[0] + 1, top_commas[1] - (top_commas[0] + 1)));

        // If the 4th top-level arg (options) is a bare integer k, convert it to
        // an 'nn=k' options string. myvector_ann_set expects a string arg; MySQL
        // sets lengths[n]=0 for integers, causing the options to be silently
        // skipped and JSON_TABLE to fail. Top-level commas are found outside
        // parens/brackets/quotes so that vector expressions like
        // myvector_construct('[1,2,3]') and a 5th filter argument such as
        // (SELECT JSON_ARRAYAGG(id) FROM t WHERE c IN (1,2)) work correctly.
        if (top_commas.size() == 3 || top_commas.size() == 4) {
            size_t abeg = top_commas[2] + 1;
            size_t aend = (top_commas.size() == 4) ? top_commas[3]
                                                   : strparams.size();
            string arg = strparams.substr(abeg, aend - abeg);
            size_t s = arg.find_first_not_of(" \t\r\n");
            size_t e = arg.find_last_not_of(" \t\r\n");
            if (s != string::npos) {
                arg = arg.substr(s, e - s + 1);
                if (arg.find_first_not_of("0123456789") == string::npos) {
                    strparams = strparams.substr(0, abeg) + " 'nn=" + arg +
                                "'" + strparams.substr(aend);
                }
            }
        }

        if (idcolexpr.length() < 2) {
            error = true;
            break;
        }
        idcolexpr = idcolexpr.substr(
            1, idcolexpr.length() - 2);  // remove the single quote

        stringstream ss;
        ss << "( " << idcolexpr << " IN "
           << "(select `myvecid` from "
           << "(select myvector_ann_set(" << strparams << ") `_mvjson`) `_mvsrc`,"
           << "JSON_TABLE(`_mvsrc`.`_mvjson`, " << '"' << "$[*]" << '"'
           << " COLUMNS(`myvecid` BIGINT PATH \"$\")) `myvector_ann`) )";

        newQuery =
            newQuery.substr(0, pos) + ss.str() + newQuery.substr(epos + 1);
    }  // while

    MYVEC_LOG_INFO("MYVECTOR_IS_ANN query rewrite \n%s.", newQuery.c_str());
    return error;
}

/* rewriteMyVectorSearch - rewrite the MYVECTOR_SEARCH[...] annotation */
bool rewriteMyVectorSearch(const string& query, string& newQuery) {
    bool error = false;
    size_t pos;

    newQuery = query;
    string delim;
    /* No nested [] in MYVECTOR_SEARCH[...] */
    while ((pos = newQuery.find(MYVECTOR_SEARCH_A)) != string::npos) {
        size_t spos = pos + MYVECTOR_SEARCH_A.length();
        size_t epos;
        if (newQuery[spos] == '[')
            delim = "]";
        else if (newQuery[spos] == '{')
            delim = "}";
        else {
            error = true;
            break;
        }
        spos += delim.length();
        if ((epos = newQuery.find(delim, spos)) == string::npos) {
            error = true;
            break;
        }

        string strparams = newQuery.substr(spos, (epos - spos));

        vector<string> annparams;
        split(strparams, annparams);

        if (annparams.size() < 4 || annparams.size() > 5) {
            MYVEC_LOG_ERROR("Incorrect MYVECTOR_SEARCH syntax : %s\nExample usage : %s",
                            strparams.c_str(),
                            MYVECTOR_SEARCH_USAGE.c_str());
            error = true;
            break;
        }

        /*  select article5 from MYVECTOR_SEARCH[test.t1, id, test.t1.v1, query,
         * n=5]; */

        string basetable = annparams[0];
        string idcol = annparams[1];
        string vecindex = annparams[2];
        string queryt = annparams[3];

        string annopt = "";
        if (annparams.size() > 4)
            annopt = annparams[4];

        stringstream ss;
        /// The query table must have a vector column named 'searchvec'
        ss << basetable << " where " << idcol << " in (select myvecid from "
           << queryt << " b, json_table(myvector_ann_set('" << vecindex << "','"
           << idcol << "', searchvec, '" << annopt << "') , " << '"' << "$[*]"
           << '"' << " COLUMNS(`myvecid` BIGINT PATH " << '"' << "$" << '"'
           << ")) `myvector_ann`)";

        newQuery = newQuery.substr(0, pos) + ss.str() +
                   newQuery.substr(epos + delim.length());
    }

    return error;
}

/* myvector_query_rewrite() - Entrypoint of pre-parse query rewrite by this
 * plugin. This routine looks for CREATE TABLE, ALTER TABLE, SELECT and
 * EXPLAIN and presence of MYVECTOR and proceeds to perform  the query
 * transformation.
 */
bool myvector_query_rewrite(const string& query, string* rewritten_query) {
    /* Check if SQL is CREATE/ALTER/SELECT/EXPLAIN */
    if (query.length() == 0 || !strchr("CcAaSsEe", query[0]))
        return false;

    /* quick top-level check and exit if no MYVECTOR* pattern found in query */
    if (!strstr(query.c_str(), "MYVECTOR"))
        return false;

    static const regex create_table("^CREATE\\s+TABLE",
                                    regex::icase | regex::nosubs);
    static const regex alter_table("^ALTER\\s+TABLE",
                                   regex::icase | regex::nosubs);
    static const regex select_stmt("^SELECT\\s+", regex::icase | regex::nosubs);
    static const regex explain_stmt("^EXPLAIN\\s+",
                                    regex::icase | regex::nosubs);

    string newQuery = "";
    *rewritten_query = query;

    if ((regex_search(query, select_stmt) ||
         regex_search(query, explain_stmt))) {
        if (strstr(query.c_str(), MYVECTOR_IS_ANN_A.c_str())) {
            if (rewriteMyVectorIsANN(query, newQuery)) {
                newQuery = "";
            }
        } else if (strstr(query.c_str(), MYVECTOR_SEARCH_A.c_str())) {
            if (rewriteMyVectorSearch(query, newQuery)) {
                newQuery = "";
            }
        }
    } else if ((regex_search(query, create_table) ||
                regex_search(query, alter_table)) &&
               (strstr(query.c_str(), MYVECTOR_COLUMN_A.c_str()))) {
        string error_msg;
        if (rewriteMyVectorColumnDef(query, newQuery, error_msg)) {
            // Escape any single quotes before embedding in SIGNAL statement.
            string safe_msg;
            safe_msg.reserve(error_msg.size());
            for (char c : error_msg)
                safe_msg += (c == '\'') ? "''" : string(1, c);
            newQuery =
                "SIGNAL SQLSTATE 'HY000' SET MESSAGE_TEXT = '" + safe_msg + "'";
        }
    }

    if (newQuery.length())
        *rewritten_query = newQuery;

    return (*rewritten_query != query);
}

PLUGIN_EXPORT bool myvector_ann_set_init(UDF_INIT* initid,
                                         UDF_ARGS* args,
                                         char* message) {
    initid->ptr = nullptr;
    if (args->arg_count < 3 || args->arg_count > 5) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;  // error
    }

    /* Filter key list (5th arg) is read as text, whatever its SQL type */
    if (args->arg_count == 5)
        args->arg_type[4] = STRING_RESULT;

    /* The query vector (3rd arg) is read by its byte length (args->lengths[2]),
     * both here and in the length check in myvector_ann_set itself. MySQL does
     * not maintain lengths[] for a non-string argument (INT_RESULT/REAL_RESULT):
     * a BIGINT expression can report a "length" of 20, passing a 16-byte check
     * for a dim=4 index while args->args[2] only ever holds 8 bytes -- an OOB
     * read that predates and survives that check. Coerce to text, the same
     * pattern already used for the filter key list above (review of audit
     * run-1, Slice 3: PR #234). */
    args->arg_type[2] = STRING_RESULT;

    /* The component build's identical function already rejects a NULL index
     * column; this one didn't, letting a NULL first argument implicitly
     * construct std::string(nullptr) inside g_indexes.get() -- undefined
     * behavior (review of audit run-1, Slice 3: PR #234). */
    if (!args->args[0]) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;  // error
    }

    char* col = args->args[0];
    AbstractVectorIndex* vi = g_indexes.get(col);
    if (!vi) {
        snprintf(message, MYSQL_ERRMSG_SIZE, ER_MYVECTOR_INDEX_NOT_FOUND " (%s)", col);
        return true;  // error
    }
    SharedLockGuard l(vi);
    if (!vi->isReady()) {  // in the collection, but no graph to search (#265)
        snprintf(message, MYSQL_ERRMSG_SIZE, ER_MYVECTOR_INDEX_NOT_LOADED " (%s)", col);
        return true;  // error
    }

    /* Room for MYVECTOR_MAX_ANN_RETURN_COUNT keys of any size */
    initid->max_length = MYVECTOR_ANN_SET_MAX_LEN;
    initid->ptr = (char*)malloc(initid->max_length);
#ifndef MYVECTOR_COMPONENT_BUILD
    (*h_udf_metadata_service)->result_set(initid, "charset", latin1);
#endif

    /* tls_distances is now a static thread_local object, no allocation needed
     */
    tls_distances->clear();

    return false;
}

PLUGIN_EXPORT void myvector_ann_set_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
    /* tls_distances is a static thread_local object, no deallocation needed.
     * Clear it to free memory used by the map entries.
     */
    tls_distances->clear();
}

PLUGIN_EXPORT char* myvector_ann_set(UDF_INIT* initid,
                                     UDF_ARGS* args,
                                     char* result,
                                     unsigned long* length,
                                     unsigned char* is_null,
                                     unsigned char* error) {
    char* col = args->args[0];
    char* idcol = args->args[1];
    FP32* searchvec = (FP32*)args->args[2];
    const char* searchoptions = nullptr;

    if (!col || !idcol || !searchvec) {
        *error = 1;
        *is_null = 1;
        *length = 0;
        return initid->ptr;
    }

    if (args->arg_count >= 4)
        searchoptions = args->args[3];

    /* Optional 5th arg: keys of the rows that may be returned, e.g.
     * (SELECT JSON_ARRAYAGG(id) FROM t WHERE ...). NULL (no matching rows)
     * returns an empty set.
     */
    unordered_set<KeyTypeInteger> allowed;
    bool filtered = (args->arg_count == 5);
    if (filtered && args->args[4] &&
        !parseKeyList(args->args[4], args->lengths[4], allowed)) {
        *error = 1;
        *is_null = 1;
        *length = 0;
        return initid->ptr;
    }

    int nn = MYVECTOR_DEFAULT_ANN_RETURN_COUNT;
    int ef_search = 0;
    if (searchoptions && args->lengths[3]) {
        MyVectorOptions vo(searchoptions);

        /* How many neighbours to return? */
        nn = vo.getIntOption("nn", MYVECTOR_DEFAULT_ANN_RETURN_COUNT);
        if (nn <= 0)
            nn = MYVECTOR_DEFAULT_ANN_RETURN_COUNT;

        nn = min((const unsigned int)nn, MYVECTOR_MAX_ANN_RETURN_COUNT);

        ef_search = vo.getIntOption("ef_search", 0);
        if (ef_search > 0)
            ef_search = min((const unsigned int)ef_search, MYVECTOR_MAX_EF_SEARCH);
    }

    AbstractVectorIndex* vi = g_indexes.get(col);
    if (!vi) {
        *error = 1;
        *is_null = 1;
        *length = 0;
        return initid->ptr;
    }
    /* get() already took the shared lock; every later return on this vi must
     * go through something that releases it, so construct the guard before
     * any check that can return -- a bare `return` here would leak the lock
     * forever (no other path decrements it), hanging a future DROP/rebuild's
     * lockExclusive() wait for readers to drain (review of audit run-1,
     * Slice 3: PR #234). */
    SharedLockGuard l(vi);

    /* args->lengths[2] is the query vector's true byte length; nothing above
     * checks it against what the index's own dimension requires before the
     * fixed-stride reads below (OOB read otherwise -- audit run-1). Mirrors
     * myvector_distance's dim1==dim2 check. */
    unsigned long expected_bytes = MyVectorExpectedVectorBytes(vi);
    if (args->lengths[2] < expected_bytes) {
        MYVECTOR_UDF_FAIL("myvector_ann_set",
                          "query vector is %lu bytes, index '%s' requires %lu.",
                          args->lengths[2], col, expected_bytes);
        *error = 1;
        *is_null = 1;
        *length = 0;
        return initid->ptr;
    }

    stringstream ss;
    if (searchvec) {
        vector<KeyTypeInteger> result;
        /* ef_search is passed per call: storing it on the shared index raced
         * with concurrent searches and stuck for later queries (#165). */
        if ((!filtered || !allowed.empty()) &&
            !vi->searchVectorNN(searchvec, vi->getDimension(), result, nn,
                                filtered ? &allowed : nullptr, ef_search)) {
            /* the graph went away after init, e.g. a failed reload (#265) */
            MYVECTOR_UDF_FAIL("myvector_ann_set", "index '%s' is not loaded.", col);
            *error = 1;
            *is_null = 1;
            *length = 0;
            return initid->ptr;
        }

        /* simple JSON list of neighbour rows Pkid */
        ss << "[";
        for (int i = 0; i < result.size(); i++) {
            if (i)
                ss << ",";
            ss << result[i];
        }
        ss << "]";
    } else {
        *is_null = 1;
        *error = 1;
        ss << "[NULL]";
    }

    *length = ss.str().length();
    result = initid->ptr;
    strcpy(result, ss.str().c_str());
    return result;
}

/* SQFloatVectorToBinaryVector - Simple scalar quantization to convert
 * a sequence of native floats to a binary vector. If the float value is
 * greater than 0, then corresponding bit is set to 1 in the binary vector.
 */
int SQFloatVectorToBinaryVector(FP32* fvec, unsigned long* ivec, int dim) {
    /* dim is already rejected as <= 0 by every caller before this runs, so
     * this division is always of two non-negative values. Ceil, not floor
     * (the plugin's own prior formula): a dim not a multiple of 8 still
     * needs a partial trailing byte (review of audit run-1, Slice 3:
     * PR #234). */
    memset(ivec, 0, ((size_t)dim + BITS_PER_BYTE - 1) / BITS_PER_BYTE);

    unsigned long elem = 0;
    unsigned long idx = 0;

    for (int i = 0; i < dim; i++) {
        elem = elem << 1;
        if (fvec[i] > 0) {
            elem = elem | 1;
        }

        if (((i + 1) % 64) == 0) {  // 8 bytes packed (i.e 64 dims in 1 ulong)
            ivec[idx] = elem;
            elem = 0;
            idx++;
        }
    }
    /* A dim not a multiple of 64 left its last (dim % 64) bits sitting in
     * elem, never flushed by the loop above -- silently discarding them and
     * returning 0 bytes for any dim < 64 (matches the component's own,
     * already-correct copy of this function; review of audit run-1, Slice 3:
     * PR #234). */
    if ((dim % 64) != 0) {
        unsigned int shift = 64 - (dim % 64);
        elem = elem << shift;
        ivec[idx] = elem;
        idx++;
    }
    return (idx * sizeof(unsigned long));  // number of bytes
}

/* Forward declaration for o=bv path */
char* myvector_construct_bv(const std::string& srctype,
                            char* src,
                            char* dst,
                            unsigned long srclen,
                            unsigned long* length,
                            unsigned char* is_null,
                            unsigned char* error);

/* Helper: perform myvector_construct conversion. Used for both constant-arg
 * caching (in init) and per-row conversion. Returns true on success.
 */
static bool myvector_construct_do_convert(char* ptr,
                                          unsigned long ptrlen,
                                          const char* opt,
                                          unsigned long optlen,
                                          char* retvec,
                                          unsigned long* retlen,
                                          unsigned char* is_null,
                                          unsigned char* error) {
    /* retvec always points sizeof(size_t) bytes into the MYVECTOR_CONSTRUCT_MAX_LEN
     * buffer allocated by myvector_construct_init (both call sites use that same
     * allocation) -- trailer is the metadata+checksum this function itself appends
     * below, so every write site must stay within capacity, not MYVECTOR_CONSTRUCT_MAX_LEN. */
#if MYSQL_VERSION_ID < 90000
    const unsigned long trailer = sizeof(unsigned int) + sizeof(ha_checksum);
#else
    const unsigned long trailer = 0;
#endif
    const unsigned long capacity = MYVECTOR_CONSTRUCT_MAX_LEN - trailer;

    bool skipConvert = false;
    if (!opt || !optlen)
        opt = "i=string,o=float";
    else {
        MyVectorOptions vo(string(opt, optlen));
        if (vo.getOption("i") == "float" && vo.getOption("o") == "float")
            skipConvert = true;
        if (vo.getOption("o") == "bv") {
            myvector_construct_bv(vo.getOption("i"),
                                 ptr,
                                 retvec,
                                 ptrlen,
                                 retlen,
                                 is_null,
                                 error);
            return (*error == 0);
        }
    }

    unsigned long len = 0;
    if (skipConvert) {
        if ((ptrlen % sizeof(FP32)) != 0) {
            *error = 1;
            return false;
        }
        if (ptrlen > capacity) {
            MYVECTOR_UDF_FAIL("myvector_construct",
                              "input vector too large: %lu bytes, max %lu.",
                              ptrlen, capacity);
            *error = 1;
            return false;
        }
        memcpy(retvec, ptr, ptrlen);
        len = ptrlen;
    } else {
        /* ptr is a raw UDF argument buffer, not necessarily NUL-terminated
         * within its allocation (MySQL does not guarantee this for a BLOB/
         * VARBINARY-typed argument) -- every scan below must stay within
         * [ptr, end) and never dereference at or past end (review of audit
         * run-1, Slice 3: PR #234). */
        const char* end = ptr + ptrlen;
        char* start = nullptr;
        char endch;
        if ((start = (char*)memchr(ptr, '[', ptrlen)))
            endch = ']';
        else if ((start = (char*)memchr(ptr, '{', ptrlen)))
            endch = '}';
        else if ((start = (char*)memchr(ptr, '(', ptrlen)))
            endch = ')';
        else {
            start = ptr;
            endch = '\0';
        }
        if (endch)
            start++;
        char* p = start;
        bool closed = (endch == '\0');
        while (p < end && *p != endch) {
            while (p < end && (*p == ' ' || *p == ','))
                p++;
            if (p >= end || *p == endch)
                break;
            char* p1 = p;
            while (p < end && *p != ' ' && *p != ',' && *p != endch)
                p++;
            char buff[64];
            size_t toklen = (size_t)(p - p1);
            /* A legitimate float literal never needs anywhere close to 63
             * characters; reject instead of silently truncating and parsing
             * whatever garbage is left -- atof() on a truncated giant digit
             * string can overflow to +-Inf with *error left at 0 (success),
             * corrupting later distance ranking instead of failing loudly
             * (review of audit run-1, Slice 3: PR #234). */
            if (toklen >= sizeof(buff)) {
                MYVECTOR_UDF_FAIL("myvector_construct",
                                  "numeric token too long (max %zu characters).",
                                  sizeof(buff) - 1);
                *error = 1;
                return false;
            }
            strncpy(buff, p1, toklen);
            buff[toklen] = 0;
            if (len + sizeof(FP32) > capacity) {
                MYVECTOR_UDF_FAIL("myvector_construct",
                                  "input vector too large: max %lu bytes.",
                                  capacity);
                *error = 1;
                return false;
            }
            FP32 fval = atof(buff);
            memcpy(&retvec[len], &fval, sizeof(FP32));
            len += sizeof(FP32);
        }
        if (p < end && *p == endch)
            closed = true;
        if (!closed) {
            MYVECTOR_UDF_FAIL("myvector_construct",
                              "missing closing delimiter.");
            *error = 1;
            return false;
        }
    }

#if MYSQL_VERSION_ID < 90000
    unsigned int metadata = MYVECTOR_V1_FP32_METADATA;
    memcpy(&retvec[len], &metadata, sizeof(metadata));
    len += sizeof(metadata);
    ha_checksum cksum = my_checksum(0, (const unsigned char*)retvec, len);
    memcpy(&retvec[len], &cksum, sizeof(cksum));
    len += sizeof(cksum);
#endif
    *retlen = len;
    return true;
}

char* myvector_construct_bv(const std::string& srctype,
                            char* src,
                            char* dst,
                            unsigned long srclen,
                            unsigned long* length,
                            unsigned char* is_null,
                            unsigned char* error) {
    /* dst always points sizeof(size_t) bytes into the same
     * MYVECTOR_CONSTRUCT_MAX_LEN-capacity buffer myvector_construct_do_convert
     * writes into -- see its own capacity comment. */
#if MYSQL_VERSION_ID < 90000
    const unsigned long trailer = sizeof(unsigned int) + sizeof(ha_checksum);
#else
    const unsigned long trailer = 0;
#endif
    const unsigned long capacity = MYVECTOR_CONSTRUCT_MAX_LEN - trailer;
    unsigned long retlen = 0;

    if (srctype == "bv") {
        if (srclen > capacity) {
            MYVECTOR_UDF_FAIL("myvector_construct",
                              "input vector too large: %lu bytes, max %lu.",
                              srclen, capacity);
            *error = 1;
            return dst;
        }
        memcpy(
            dst, src, srclen);  // src is bytes representing the binary vector
        retlen = srclen;
    } else if (srctype == "float") {
        int dim = MyVectorDimFromStorageLength(srclen);
        /* dim <= 0 (e.g. srclen too short) must be rejected outright, not
         * treated as "0 bytes needed": SQFloatVectorToBinaryVector's own
         * memset(ivec, 0, dim / BITS_PER_BYTE) divides a signed dim by an
         * unsigned constant, so a negative dim silently becomes a ~4-billion
         * byte count instead of a negative one, overflowing dst far worse
         * than any oversized-but-positive dim this check already catches
         * (review of audit run-1, Slice 3: PR #234). */
        if (dim <= 0) {
            MYVECTOR_UDF_FAIL("myvector_construct",
                              "input vector too short to derive a dimension.");
            *error = 1;
            return dst;
        }
        unsigned long predicted_bytes =
            (((unsigned long)dim + 63) / 64) * sizeof(unsigned long);
        if (predicted_bytes > capacity) {
            MYVECTOR_UDF_FAIL("myvector_construct",
                              "input vector too large: dim %d, max %lu bytes.",
                              dim, capacity);
            *error = 1;
            return dst;
        }
        retlen =
            SQFloatVectorToBinaryVector((FP32*)src, (unsigned long*)dst, dim);
    } else if (srctype == "string") {
        /* src is a raw UDF argument buffer, not necessarily NUL-terminated
         * within its allocation (MySQL does not guarantee this for a BLOB/
         * VARBINARY-typed argument) -- every scan below must stay within
         * [src, end) and never dereference at or past end (review of audit
         * run-1, Slice 3: PR #234). */
        const char* end = src + srclen;
        char *start = nullptr, *ptr = nullptr;
        char endch;

        if ((start = (char*)memchr(src, '[', srclen)))
            endch = ']';
        else if ((start = (char*)memchr(src, '{', srclen)))
            endch = '}';
        else if ((start = (char*)memchr(src, '(', srclen)))
            endch = ')';
        else {
            start = src;
            endch = '\0';
        }
        if (endch)
            start++;

        ptr = start;
        bool closed = (endch == '\0');

        while (ptr < end && *ptr != endch) {
            while (ptr < end && (*ptr == ' ' || *ptr == ','))
                ptr++;
            if (ptr >= end || *ptr == endch)
                break;
            char* p1 = ptr;
            while (ptr < end && *ptr != ' ' && *ptr != ',' && *ptr != endch)
                ptr++;
            char buff[64];
            size_t toklen = (size_t)(ptr - p1);
            /* A legitimate 0-255 byte-value token never needs anywhere close
             * to 63 characters; reject instead of silently truncating and
             * parsing whatever garbage is left -- atoi() on a truncated giant
             * digit string is UB on overflow (commonly, but not reliably,
             * saturating) with *error left at 0 (success) either way (review
             * of audit run-1, Slice 3: PR #234). */
            if (toklen >= sizeof(buff)) {
                MYVECTOR_UDF_FAIL("myvector_construct",
                                  "byte-value token too long (max %zu characters).",
                                  sizeof(buff) - 1);
                *error = 1;
                return dst;
            }

            strncpy(buff, p1, toklen);
            buff[toklen] = 0;

            if (retlen >= capacity) {
                MYVECTOR_UDF_FAIL("myvector_construct",
                                  "input vector too large: max %lu bytes.",
                                  capacity);
                *error = 1;
                return dst;
            }
            /* atoi() has no error signal at all: a malformed or out-of-range
             * token (e.g. "9999999999") silently returns some int value,
             * narrowed into the unsigned char written below with *error left
             * at 0 (success) -- validate with strtol()'s real error signals
             * instead, matching the component's own parser (review of audit
             * run-1, Slice 3: PR #234). */
            char* endptr = nullptr;
            errno = 0;
            long byteval = strtol(buff, &endptr, 10);
            if (endptr == buff || *endptr != '\0' || errno == ERANGE ||
                byteval < 0 || byteval > 255) {
                MYVECTOR_UDF_FAIL("myvector_construct",
                                  "byte-value token out of range: '%s' (want 0-255).",
                                  buff);
                *error = 1;
                return dst;
            }
            dst[retlen] = (unsigned char)byteval;

            retlen += sizeof(unsigned char);
        }  // while
        if (ptr < end && *ptr == endch)
            closed = true;
        if (!closed) {
            MYVECTOR_UDF_FAIL("myvector_construct",
                              "missing closing delimiter.");
            *error = 1;
            return dst;
        }
    }  // else

#if MYSQL_VERSION_ID < 90000
    unsigned int metadata = MYVECTOR_V1_BV_METADATA;
    memcpy(&dst[retlen], &metadata, sizeof(metadata));
    retlen += sizeof(metadata);

    ha_checksum cksum = my_checksum(0, (const unsigned char*)dst, retlen);
    memcpy(&dst[retlen], &cksum, sizeof(cksum));
    retlen += sizeof(cksum);
#endif
    *length = retlen;
    return dst;
}

PLUGIN_EXPORT bool myvector_construct_init(UDF_INIT* initid,
                                           UDF_ARGS* args,
                                           char* message) {
    if (args->arg_count < 1 || args->arg_count > 2) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;  // error
    }
    /* args->lengths[0] is trusted throughout myvector_construct_do_convert/
     * myvector_construct_bv to size reads and derive a dimension from the
     * first argument's raw bytes. MySQL does not maintain lengths[] for a
     * non-string argument (INT_RESULT/REAL_RESULT) -- its "length" is the
     * value's maximum printable width, not the size of the 8-byte buffer
     * args->args[0] actually points to, so those checks could pass while
     * still reading past it. Unlike myvector_ann_set's query vector, this
     * can't be fixed by coercing to STRING_RESULT: the i=float input mode
     * expects raw FP32 bytes, and coercing would convert a numeric literal
     * to its decimal text instead. Reject outright (review of audit run-1,
     * Slice 3: PR #234). */
    if (args->arg_type[0] != STRING_RESULT) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;  // error
    }
    initid->max_length = MYVECTOR_CONSTRUCT_MAX_LEN;
    size_t alloc_size = sizeof(size_t) + MYVECTOR_CONSTRUCT_MAX_LEN;
    char* buf = (char*)malloc(alloc_size);
    if (!buf) {
        strcpy(message, "myvector_construct: malloc failed");
        return true;
    }
    *(size_t*)buf = 0;  // 0 = no cache

    /* Issue #79: cache only when ALL args are constant. If arg_count >= 2 and
     * args[1] is non-constant (NULL in init), we must not cache, else we would
     * ignore per-row options and return incorrect results. */
    bool can_cache = (args->args[0] != nullptr && args->lengths[0] > 0);
    if (args->arg_count >= 2 && args->args[1] == nullptr)
        can_cache = false;  // options vary per row
    if (can_cache) {
        const char* opt =
            (args->arg_count >= 2 && args->args[1]) ? args->args[1] : nullptr;
        unsigned long optlen =
            (args->arg_count >= 2 && args->args[1]) ? args->lengths[1] : 0;
        unsigned char is_null = 0, err = 0;
        unsigned long result_len = 0;
        if (myvector_construct_do_convert(args->args[0],
                                          args->lengths[0],
                                          opt,
                                          optlen,
                                          buf + sizeof(size_t),
                                          &result_len,
                                          &is_null,
                                          &err) &&
            !err) {
            *(size_t*)buf = result_len;
        }
    }
    initid->ptr = buf;
    return false;
}

/* SQL function : MYVECTOR_CONSTRUCT(embedding_string)
 *   Input   : Embedding vector string e.g
 *             "[-0.006929283495992422 -0.005336422007530928 ...]"
 *   Returns : Serialized "myvector" to store in VARBINARY column.
 *             Each floating point value in the embedding vector string is
 *             converted to a 4-byte "FP32" (IEEE754). At the end, 2 4-byte
 *             integers are added :-
 *             1) 4-byte Metadata
 *             2) 4-byte Checksum (computed from all the FP32s plus Metadata)
 *
 *             If input string is NULL, then NULL is returned.
 */

PLUGIN_EXPORT char* myvector_construct(UDF_INIT* initid,
                                       UDF_ARGS* args,
                                       char* result,
                                       unsigned long* length,
                                       unsigned char* is_null,
                                       unsigned char* error) {
    size_t* cache_len = (size_t*)initid->ptr;
    if (*cache_len > 0) {
        *length = *cache_len;
        return initid->ptr + sizeof(size_t);
    }

    char* ptr = args->args[0];
    if (!ptr) {
        *is_null = 1;
        return initid->ptr + sizeof(size_t);
    }

    const char* opt = (args->arg_count >= 2 && args->args[1]) ? args->args[1] : nullptr;
    unsigned long optlen =
        (args->arg_count >= 2 && args->args[1]) ? args->lengths[1] : 0;

    /* o=bv branches to myvector_construct_bv - not handled by helper */
    if (opt && optlen) {
        MyVectorOptions vo(string(opt, optlen));
        if (vo.getOption("o") == "bv")
            return myvector_construct_bv(vo.getOption("i"),
                                         ptr,
                                         initid->ptr + sizeof(size_t),
                                         args->lengths[0],
                                         length,
                                         is_null,
                                         error);
    }

    unsigned long retlen = 0;
    if (!myvector_construct_do_convert(ptr,
                                        args->lengths[0],
                                        opt,
                                        optlen,
                                        initid->ptr + sizeof(size_t),
                                        &retlen,
                                        is_null,
                                        error))
        return initid->ptr + sizeof(size_t);

    *length = retlen;
    return initid->ptr + sizeof(size_t);
}

PLUGIN_EXPORT void myvector_construct_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
}

PLUGIN_EXPORT bool myvector_display_init(UDF_INIT* initid,
                                         UDF_ARGS* args,
                                         char* message) {
    if (args->arg_count == 0 || args->arg_count > 2) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;  // error
    }
    initid->max_length = MYVECTOR_DISPLAY_MAX_LEN;
    initid->ptr = (char*)malloc(MYVECTOR_DISPLAY_MAX_LEN);
#ifndef MYVECTOR_COMPONENT_BUILD
    (*h_udf_metadata_service)->result_set(initid, "charset", latin1);
#endif
    return false;
}

PLUGIN_EXPORT char* myvector_display(UDF_INIT* initid,
                                     UDF_ARGS* args,
                                     char* result,
                                     unsigned long* length,
                                     char* is_null,
                                     char* error) {
    unsigned char* bvec = (unsigned char*)args->args[0];
    FP32* fvec = (FP32*)args->args[0];
    if (!bvec || !args->lengths[0]) {
        *is_null = 1;  // NULL in, NULL out, for this row only (#170)
        return result;
    }

    /* We assume MySQL passes the VARBINARY value aligned correctly i.e aligned
     * at highest 8 bytes. Need to verify that when supporting double, FP16 etc.
     */

    int precision = 0;
    if (args->arg_count > 1 && args->args[1] && args->lengths[1]) {
        precision = atoi(args->args[1]);
    }
    if (!precision)
        precision = MYVECTOR_DISPLAY_DEF_PREC;

    stringstream ostr;

#if MYSQL_VERSION_ID < 90000
    ha_checksum cksum1;
    char* raw = args->args[0];
    /* Checksum is at the end */
    memcpy((char*)&cksum1,
           &(raw[args->lengths[0] - sizeof(ha_checksum)]),
           sizeof(ha_checksum));
    ha_checksum cksum2 = my_checksum(
        0, (const unsigned char*)raw, args->lengths[0] - sizeof(ha_checksum));
    if (cksum1 != cksum2) {
        *error = 1;
        return "<invalid vector>";
    }
#endif

    int dim = 0;
#if MYSQL_VERSION_ID < 90000
    unsigned int metadata = 0;
    memcpy((char*)&metadata,
           &bvec[args->lengths[0] - MYVECTOR_COLUMN_EXTRA_LEN],
           sizeof(metadata));

    if (metadata == MYVECTOR_V1_FP32_METADATA) {
        bvec = nullptr;
        dim = MyVectorDimFromStorageLength(args->lengths[0]);
    } else if (metadata == MYVECTOR_V1_BV_METADATA) {
        fvec = nullptr;
        dim = MyVectorBVDimFromStorageLength(args->lengths[0]);
        dim = dim / 8; /* bit-packet */
    } else {           /* 'old' v0 vectors */
        bvec = nullptr;
        dim = (args->lengths[0]) / sizeof(FP32);
    }
#else
    dim = MyVectorDimFromStorageLength(args->lengths[0]);
#endif

    ostr << "[";
    ostr << std::setprecision(precision);
    for (int i = 0; i < dim; i++) {
        if (i)
            ostr << ", ";
        if (fvec) {
            ostr << *fvec;
            fvec++;
        } else {
            ostr << (unsigned int)*bvec;
            bvec++;
        }
    }
    ostr << "]";

    result = initid->ptr;
    strcpy(result, ostr.str().c_str());
    *length = ostr.str().length();

    return result;
}

PLUGIN_EXPORT void myvector_display_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
}

/* UDF MYVECTOR_DISTANCE() Implementation */
PLUGIN_EXPORT bool myvector_distance_init(UDF_INIT* initid,
                                          UDF_ARGS* args,
                                          char* message) {
    if (args->arg_count < 2 || args->arg_count > 3) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;  /// error
    }
    initid->maybe_null = true;
    initid->ptr = nullptr;
    /* A constant metric is checked once, here, and its function cached: an
     * unknown name fails the statement before any row is read (#170). */
    if (args->arg_count == 3 && args->args[2]) {
        MyVectorDistanceFn fn = myvector_distance_fn(args->args[2], args->lengths[2]);
        if (!fn) {
            snprintf(message, MYSQL_ERRMSG_SIZE,
                     "myvector_distance(): unknown distance metric '%.*s'; "
                     "use L2, EUCLIDEAN, Cosine or IP",
                     (int)std::min<unsigned long>(args->lengths[2], 64), args->args[2]);
            return true;
        }
        initid->ptr = reinterpret_cast<char*>(fn);
    }
    return false;
}

PLUGIN_EXPORT bool myvector_construct_binaryvector_init(UDF_INIT* initid,
                                                        UDF_ARGS* args,
                                                        char* message) {
    if (args->arg_count != 1) {
        strcpy(message,
               "Incorrect arguments, usage : "
               "myvector_construct_binary_vector(vec_col_expr)");
        return true;  // error
    }
    initid->max_length = 1024;
    initid->ptr = (char*)malloc(initid->max_length);
    return false;
}

PLUGIN_EXPORT bool myvector_hamming_distance_init(UDF_INIT* initid,
                                                  UDF_ARGS* args,
                                                  char* message) {
    return false;
}

PLUGIN_EXPORT double myvector_hamming_distance(UDF_INIT*,
                                               UDF_ARGS* args,
                                               char* is_null,
                                               char*) {
    double dist = 0.0;
    unsigned long* v1 = (unsigned long*)(args->args[0]);
    unsigned long* v2 = (unsigned long*)(args->args[1]);

    size_t dim = args->lengths[0] * 8;

    return HammingDistanceFn(v1, v2, &dim);
}

PLUGIN_EXPORT double myvector_distance(UDF_INIT* initid,
                                       UDF_ARGS* args,
                                       char* is_null,
                                       char* error) {
    FP32* v1 = (FP32*)(args->args[0]);
    FP32* v2 = (FP32*)(args->args[1]);

    /* NULL in, NULL out, for this row only. Setting *error here made every
     * later row NULL too (#170). */
    if (!v1 || !v2 || !args->lengths[0] || !args->lengths[1]) {
        *is_null = 1;
        return 0.0;
    }

    int dim1 = MyVectorDimFromStorageLength(args->lengths[0]);
    int dim2 = MyVectorDimFromStorageLength(args->lengths[1]);
    /* Different dimensions are an error, not a distance over the shorter
     * length: that could return 0, a "perfect match" (#171). */
    if (dim1 != dim2 || dim1 <= 0) {
        MYVECTOR_UDF_FAIL("myvector_distance",
                          "vectors have different dimensions (%d and %d)", dim1, dim2);
        *error = 1;
        return 0.0;
    }

    MyVectorDistanceFn distfn = computeL2Distance;  // default
    if (initid->ptr) {
        distfn = reinterpret_cast<MyVectorDistanceFn>(initid->ptr);
    } else if (args->arg_count == 3) {
        if (!args->args[2]) {
            *is_null = 1;  // NULL metric: NULL distance
            return 0.0;
        }
        distfn = myvector_distance_fn(args->args[2], args->lengths[2]);
        if (!distfn) {
            MYVECTOR_UDF_FAIL("myvector_distance",
                              "unknown distance metric '%.*s'; use L2, EUCLIDEAN, Cosine or IP",
                              (int)std::min<unsigned long>(args->lengths[2], 64), args->args[2]);
            *error = 1;
            return 0.0;
        }
    }
    return distfn(v1, v2, dim1);
}

PLUGIN_EXPORT void myvector_distance_deinit(UDF_INIT* initid) {}

/* See myvector.h. The message fits the buffer MySQL gives a UDF's init
 * function (MYSQL_ERRMSG_SIZE bytes). */
bool myvector_refuse_index_admin_udf(const char* udf_name, char* message) {
    if (myvector_caller_is_index_admin())
        return false;
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s() requires the " MYVECTOR_ADMIN_PRIVILEGE
             " privilege. Use the MYVECTOR_INDEX_* procedures.",
             udf_name);
    return true;
}

/* myvector_search_open_udf returns index status and messages that can be
 * longer than MySQL's 255-byte UDF result buffer (the status grew with the
 * online skip counts, #205), so it writes to its own MYVECTOR_BUFF_SIZE buffer,
 * the size of the VARCHAR(1024) the SQL procedures read it into. */
PLUGIN_EXPORT bool myvector_search_open_udf_init(UDF_INIT* initid,
                                                 UDF_ARGS* args,
                                                 char* message) {
    if (args->arg_count != 5) {
        strcpy(message, "Incorrect arguments to MyVector internal UDF.");
        return true;
    }
    /* Every action: build, refresh, load, save, drop and the moves change the
     * index, and status describes a table the caller may have no access to.
     * The work runs through the myvector.cnf connection, so the caller's own
     * table privileges are never consulted (#387). */
    if (myvector_refuse_index_admin_udf("myvector_search_open_udf", message))
        return true;
    initid->ptr = static_cast<char*>(malloc(MYVECTOR_BUFF_SIZE));
    if (!initid->ptr) {
        strcpy(message, "MyVector: out of memory.");
        return true;
    }
    initid->max_length = MYVECTOR_BUFF_SIZE - 1;
    return false;
}

void BuildMyVectorIndexSQL(const char* db,
                           const char* table,
                           const char* idcol,
                           const char* veccol,
                           const char* action,
                           const char* trackingColumn,
                           AbstractVectorIndex* vi,
                           char* errorbuf,
                           const MyVectorBuildResetFn& resetIndex);

bool ValidateVectorIndexRequest(const char* vecid,
                                const char* pkidcol,
                                string& comment,
                                string& error);

void myvector_open_index_impl(char* vecid,
                              char* details,
                              char* pkidcol,
                              char* action,
                              char* extra,
                              char* result,
                              bool validateAgainstSchema) {
    bool existing = true;

    /* myvector_search_open_udf is SQL-registered like any ordinary function;
     * nothing prevents a caller from invoking it directly instead of through
     * MYVECTOR_INDEX_INTERNAL (sql/myvectorplugin.sql), which would otherwise
     * be the only thing confirming `vecid` names a real MYVECTOR column and
     * that `details`/`pkidcol` describe it truthfully. Re-derive the same
     * facts here, from information_schema, for every externally-triggered
     * call (validateAgainstSchema is false only for the plugin's own
     * startup scan in OpenAllOnlineVectorIndexes, which already read this
     * same comment from information_schema moments earlier). `details` is
     * replaced with the column's real comment on success: a caller's own
     * "details" string is never trusted past this point.
     */
    string validatedComment;
    const char* effective_details = details;
    if (validateAgainstSchema) {
        string validationError;
        if (!ValidateVectorIndexRequest(
                vecid, pkidcol, validatedComment, validationError)) {
            snprintf(result, 255, "ERROR: %.200s", validationError.c_str());
            return;
        }
        effective_details = validatedComment.c_str();
    }

    /* Admin operations usecases :-

     1. Load rows into base table -> call myvector("build"). If VectorIndex is
     already populated, it will be discarded and rebuilt. Persist index after
     build!
     2. Patch existing rows, delete a few rows, insert new rows -> call
     myvector("build")
     3. Any trouble with existing index  -> call myvector("drop")
     4. After reboot/restart VM -> call myvector("load") (or myvector("build"))
     5. If tracking column technique -> call myvector("refresh") - index should
     be loaded first. refresh will not persist. After reboot/restart, call
     myvector("load") followed by myvector("refresh")
     6. For explicit persist  -> call myvector("save"), needed after "refresh"
    */

    /* A missing or unknown type in the column comment is an error, not a KNN
     * index. build, refresh and load read the comment, so check it even when
     * the index is already open; status, drop and save do not, so an index
     * whose comment was later broken can still be dropped.
     */
    string itype = MyVectorOptions(effective_details).getOption("type");
    if (!strcmp(action, "replica_warning")) {
        /* RFC-005 4.8, asked by the procedures after a build or a move to
         * storage=innodb: "" or a warning for the caller. */
        snprintf(result, 255, "%s", myvector_replica_warning(vecid, effective_details).c_str());
        return;
    }
    if (!strcmp(action, "online_warning")) {
        /* #380, asked by the procedures after a build or a load: "" or a
         * warning that nothing applies row changes to this online index. */
        snprintf(result, 255, "%s", myvector_online_warning(vecid, effective_details).c_str());
        return;
    }
    const bool migrates = !strcmp(action, "migrate") || !strcmp(action, "migrate_finish");
    /* "note": the follower thread asks for the column's comment to be read
     * again (it may name another storage by now), and nothing else. */
    const bool notes = !strcmp(action, "note");
    bool readsComment = !strcmp(action, "build") || !strcmp(action, "refresh") ||
                        !strcmp(action, "load") || migrates || notes;
    AbstractVectorIndex* vi = nullptr;
    /* Mark the build in progress before looking the index up, so a DROP seen
     * by the binlog listener meanwhile doesn't retire the object this build is
     * filling (#286 review). Cleared on every return. */
    struct BuildMark {
        std::string name;
        explicit BuildMark(const char* n) : name(n ? n : "") {
            if (!name.empty()) g_indexes.beginBuild(name);
        }
        ~BuildMark() {
            if (!name.empty()) g_indexes.endBuild(name);
        }
    } buildMark(!strcmp(action, "build") ? vecid : nullptr);
    if (!readsComment || isValidIndexType(itype))
        vi = g_indexes.get(vecid);
    /* build reads the column's current COMMENT. An index still open from an
     * earlier COMMENT -- or from an earlier table of the same name that was
     * dropped and recreated -- keeps the space, dim, M, ef and size it was
     * created with, so rebuilding it silently used the old metric and
     * parameters (#283). Drop it and open a new one from the current options. */
    bool droppedForOptions = false;  // the index of the earlier options is gone
    if (vi && !strcmp(action, "build") &&
        vi->getOptions() != effective_details) {
        /* Replicated mode: a build this server may not do (RFC-005 4.10) is
         * refused before the index it serves is given up. Checked again
         * below for the index as opened from the new options. */
        string refused = vi->writeProblem(action);
        if (myvector_index_store() != nullptr && myvector_index_store()->replicated()) {
            string wanted = MyVectorOptions(effective_details).getOption("storage");
            transform(wanted.begin(), wanted.end(), wanted.begin(),
                      [](unsigned char c) { return static_cast<char>(tolower(c)); });
            if (wanted == "innodb") {
                /* The new options may name InnoDB for an index that is on files. */
                if (refused.empty())
                    refused = myvector_index_store()->writeProblem(vecid,
                                                                   IndexStore::Write::Build);
            } else if (!refused.empty()) {
                /* The column names files now, and the object was opened when
                 * it named InnoDB (this server did not see the move to
                 * files, only its end). A build writes this server's own
                 * files then, and no row of another server's (4.11). */
                IndexStore::Info row;
                std::string ierr;
                if (myvector_index_store()->info(vecid, &row, &ierr) && row.format == 2 &&
                    !row.writer)
                    refused.clear();
            }
        }
        if (!refused.empty()) {
            vi->unlockShared();
            snprintf(result, 255, "ERROR: index %.60s: %.180s", vecid, refused.c_str());
            return;
        }
        MYVEC_LOG_INFO("Index %s: the column options changed since the index was "
                       "opened (%s -> %s); rebuilding it from the new options.",
                       vecid, vi->getOptions().c_str(), effective_details);
        vi->unlockShared();  /// taken by get(); closeAndDrop needs it released
        const string current(effective_details);
        droppedForOptions =
            g_indexes.closeAndDrop(vecid, myvector_index_dir,
                                   [&current](AbstractVectorIndex* idx) {
                                       return idx->getOptions() != current;
                                   },
                                   false, nullptr, /* replaced = */ true);
        /// kept if another build already replaced it; has() first, so the usual
        /// case (gone) doesn't log get()'s "index not found" error
        vi = g_indexes.has(vecid) ? g_indexes.get(vecid) : nullptr;
        if (vi && vi->getOptions() != current) {
            /* still the stale one (only possible in a race): give up safely */
            vi->unlockShared();
            snprintf(result, 255,
                     "ERROR: index %.80s is being changed by another session;"
                     " retry the build.", vecid);
            return;
        }
    }
    if (!vi) {
        if (isValidIndexType(itype))
            vi = g_indexes.open(vecid, effective_details, action);
        if (!vi) {
            /* result is at least 255 bytes (MySQL's UDF string buffer) */
            if (itype.empty())
                snprintf(result,
                         255,
                         "ERROR: missing index type for %.80s."
                         " Use type=KNN, HNSW or HNSW_BV",
                         vecid);
            else if (!isValidIndexType(itype))
                snprintf(result,
                         255,
                         "ERROR: unknown index type '%.40s' for %.80s."
                         " Use type=KNN, HNSW or HNSW_BV",
                         itype.c_str(),
                         vecid);
            else
                strcpy(result, "Failed to open index");
            return;
        }
        /* open() returns an index another session opened meanwhile rather than
         * replace it; if that one came from an older COMMENT, don't build it
         * with the wrong options (#286 review). */
        if (!strcmp(action, "build") && vi->getOptions() != effective_details) {
            vi->unlockShared();
            snprintf(result, 255,
                     "ERROR: index %.80s is being changed by another session;"
                     " retry the build.", vecid);
            return;
        }
        existing = false;
    }
    SharedLockGuard l(vi);

    /* The comment's storage= may have changed since the index was opened
     * (MYVECTOR_INDEX_MIGRATE, or an ALTER TABLE that arrived by replication):
     * a load moves the index to the backend it names (RFC-005 4.11). */
    string migrateProblem;
    if (migrates && myvector_index_store() != nullptr &&
        myvector_index_store()->replicated()) {
        /* Replicated mode (4.10, 4.11): only where a build is allowed, which
         * is the server that writes the index rows. */
        bool to_innodb = false;
        const string to(extra ? extra : "");
        if (to.empty() || !myvector_parse_storage(to, &to_innodb))
            ;  // an unknown target: migrate() says so
        else
            migrateProblem =
                myvector_index_store()->writeProblem(vecid, IndexStore::Write::Build);
    }
    const bool migrateRefused = !migrateProblem.empty();
    if (!strcmp(action, "load") || notes || (migrates && !migrateRefused))
        vi->noteComment(effective_details);
    if (notes)
        return;

    /* storage=innodb needs the component, GTID mode and a writable server, and
     * doesn't take online=Y until RFC-005 Phase 1b: refuse before any work. */
    if (!strcmp(action, "build") || !strcmp(action, "load") ||
        !strcmp(action, "refresh") || !strcmp(action, "save")) {
        string problem = vi->storageProblem();
        if (!problem.empty()) {
            snprintf(result, 255, "ERROR: %.240s", problem.c_str());
            return;
        }
    }

    /* Replicated mode (RFC-005 4.10): only an index's writer changes its
     * stored rows, a replica creates none, and rows of the other mode are
     * left alone. Refused before anything in memory is touched. */
    if (!strcmp(action, "build") || !strcmp(action, "refresh") ||
        !strcmp(action, "save") || !strcmp(action, "drop")) {
        string problem = vi->writeProblem(action);
        if (!problem.empty()) {
            snprintf(result, 255, "ERROR: index %.60s: %.180s", vecid, problem.c_str());
            return;
        }
    }

    string trackingColumn = "";
    int nthreads = 0;

    MyVectorOptions vo(effective_details);
    if (vo.getOption("track").length()) {
        trackingColumn = vo.getOption("track");
    }
    if (!strcmp(action, "refresh") && !trackingColumn.length()) {
        strcpy(result, "Tracking column not found for incremental refresh.");
        return;
    }
    if (vo.getOption("threads").length()) {  // override
        nthreads = vo.getIntOption("threads", myvector_index_bg_threads);
    } else {
        nthreads = myvector_index_bg_threads;
    }

    /* From rebuildIndex() to the end of the build, however it ends. */
    struct BuildEnd {
        AbstractVectorIndex* index = nullptr;
        ~BuildEnd() {
            if (index)
                index->buildEnded();
        }
    } buildEnd;
    if (migrates) {
        /* RFC-005 4.11, steps 1 and 3 of MYVECTOR_INDEX_MIGRATE; the procedure
         * changes the column comment between them. extra: 'innodb' or 'file'. */
        const string target(extra ? extra : "");
        string err;
        string upper_type = itype;
        transform(upper_type.begin(), upper_type.end(), upper_type.begin(),
                  [](unsigned char c) { return static_cast<char>(toupper(c)); });
        if (upper_type == "KNN") {
            err = "storage= is for HNSW indexes; a KNN index is kept in memory only";
        } else if (migrateRefused) {
            err = migrateProblem;
        } else if (!strcmp(action, "migrate")) {
            /* Not in memory: load the copy that is complete, which also
             * finishes a move the comment already names. In replicated mode
             * that may be the copy an unfinished move left in InnoDB, on a
             * server that has no files of its own (it took the index over). */
            if (!vi->isReady() && !vi->loadIndex(myvector_index_dir, true)) {
                err = vi->storageError();
                if (err.empty())
                    err = vi->hasSavedIndex(myvector_index_dir)
                              ? "it could not be loaded (see the server log)"
                              : "it has no saved index; build it with MYVECTOR_INDEX_BUILD";
            }
            if (err.empty())
                err = vi->migrate(target, myvector_index_dir);
        } else {
            err = vi->migrateFinish(target, myvector_index_dir);
        }
        if (!err.empty())
            snprintf(result, 255, "ERROR: index %.60s was not moved: %.170s", vecid,
                     err.c_str());
    } else if (!strcmp(action, "save")) {
        if (!vi->saveIndex(myvector_index_dir)) {
            string why = vi->storageError();
            if (!why.empty())
                snprintf(result, 255, "ERROR: index could not be saved: %.200s",
                         why.c_str());
            else
                strcpy(result,
                       "ERROR: index could not be saved to disk"
                       " (see the server log)");
        }
    } else if (!strcmp(action, "status")) {
        string s = vi->getStatus();
        string idx(vecid);  // db.table.column; skips are counted per db.table
        s += myvector_online_skip_status(idx.substr(0, idx.rfind('.')));
        /* result holds MYVECTOR_BUFF_SIZE bytes: the UDF's own buffer, or the
         * caller's in the component's startup load */
        snprintf(result, MYVECTOR_BUFF_SIZE, "%s", s.c_str());
    } else if (!strcmp(action, "drop")) {
        /* Free the graph only once no search or binlog worker uses it, and
         * without holding the collection mutex while waiting (#285 review). */
        l.release();
        vi->unlockShared();
        string dropError;
        g_indexes.closeAndDrop(vecid, myvector_index_dir, nullptr, false, &dropError);
        vi = nullptr;
        if (!dropError.empty())  // storage=innodb: the stored rows are still there
            snprintf(result, 255, "ERROR: index removed from memory, but %.200s",
                     dropError.c_str());
    }

    else if (!strcmp(action, "load")) {
        MYVEC_LOG_DEBUG("Loading index %s.", vecid);
        /* An explicit MYVECTOR_INDEX_LOAD (validateAgainstSchema: a UDF call)
         * needs saved files; the startup loaders don't, so an online index
         * that was never built still starts empty (RFC-005 Phase 0). The
         * in-memory index, if any, is left as it is. */
        // also reloads; searches wait while the graph is replaced
        if (!vi->loadIndex(myvector_index_dir, validateAgainstSchema)) {
            /* The decision was made under the graph lock; this only picks the
             * message, so a file appearing or vanishing now can't matter. */
            if (!vi->hasSavedIndex(myvector_index_dir))
                snprintf(result,
                         255,
                         "ERROR: no saved index for %.80s. Build it with"
                         " MYVECTOR_INDEX_BUILD.",
                         vecid);
            else if (vi->storageError().find("again in a moment") != string::npos ||
                     vi->storageError().find("myvector_index_replication") != string::npos)
                snprintf(result, 255, "ERROR: index %.60s was not loaded: %.160s.",
                         vecid, vi->storageError().c_str());
            else if (!vi->storageError().empty())
                snprintf(result,
                         255,
                         "ERROR: index %.60s could not be loaded: %.120s. Rebuild it"
                         " with MYVECTOR_INDEX_BUILD.",
                         vecid, vi->storageError().c_str());
            else
                snprintf(result,
                         255,
                         "ERROR: index %.80s could not be loaded from disk (see"
                         " the server log). Rebuild it with MYVECTOR_INDEX_BUILD.",
                         vecid);
        }
    } else if (!strcmp(action, "refresh")) {
        /* The checks above saw the index as it was then. In replicated mode
         * the follower thread may have put its writer's copy in the graph's
         * place since (4.11): rows are not added to that. From here to the
         * end of the refresh it does not. */
        if (!vi->refreshBegan()) {
            snprintf(result, 255,
                     "ERROR: index %.80s: this server follows another for it now; "
                     "refresh it on the server that writes it",
                     vecid);
            return;
        }
        buildEnd.index = vi;
        if (nthreads >= 2)
            vi->startParallelBuild(nthreads);
    }

    /* A rebuilt or reloaded index: a skip of a reason already warned about is
     * worth a new warning (#205). */
    if (!strcmp(action, "load") || !strcmp(action, "build")) {
        string idx(vecid);
        myvector_online_skip_rearm(idx.substr(0, idx.rfind('.')));
    }

    if (!strcmp(action, "build") || !strcmp(action, "refresh")) {
        const string indexName(vecid);  /// vecid is split in place below
        char errorbuf[1024];
        char *db, *table, *veccol;
        db = vecid;
        table = strchr(db, '.');
        *table = 0;
        table++;
        veccol = strchr(table, '.');
        *veccol = 0;
        veccol++;
        /* A build drops the index that is there, in memory and saved, and
         * starts an empty one. It does that only once it has the table's rows
         * (#399): BuildMyVectorIndexSQL calls this when it has connected,
         * locked the table and read the rows, and before it adds the first
         * one. A build that fails earlier leaves the index as it was. */
        bool indexReset = false;
        MyVectorBuildResetFn resetIndex;
        if (!strcmp(action, "build"))
            resetIndex = [&](std::string* why) {
                /* Replicated mode: the check above saw the index as it was
                 * before the rows were read; the follower thread may have
                 * put its writer's copy in the graph's place since. */
                string problem = vi->writeProblem(action);
                if (!problem.empty()) {
                    *why = "ERROR: index " + indexName + ": " + problem;
                    return false;
                }
                vi->rebuildIndex(myvector_index_dir);  // drop and start new, atomically
                buildEnd.index = vi;
                if (nthreads >= 2)
                    vi->startParallelBuild(nthreads);
                indexReset = true;
                return true;
            };
        BuildMyVectorIndexSQL(db,
                              table,
                              pkidcol,
                              veccol,
                              action,
                              trackingColumn.c_str(),
                              vi,
                              errorbuf,
                              resetIndex);
        if (!strcmp(action, "build") && !indexReset) {
            /* The build ended before it reset the index: nothing was dropped,
             * and nothing is saved over what is there (#399). errorbuf says
             * why; it never says SUCCESS here, but a caller must not read a
             * build that added no row as one. (Except the index of the
             * column's earlier options, which was dropped above to open this
             * one: say so.) */
            if (!strncmp(errorbuf, "SUCCESS", 7))
                snprintf(errorbuf, sizeof(errorbuf), "ERROR: the table could not be read");
            const size_t len = strnlen(errorbuf, sizeof(errorbuf));
            snprintf(result, MYVECTOR_BUFF_SIZE, "%.850s%s The index was not built; %s",
                     errorbuf, len > 0 && errorbuf[len - 1] == '.' ? "" : ".",
                     droppedForOptions
                         ? "the one built from the column's earlier options was dropped "
                           "before the build."
                         : "it is left as it was.");
            return;
        }
        strcpy(result, errorbuf);
        /* Only a refresh that worked says when: after an error the watermark
         * is the one of the refresh or build before it. */
        if (!strcmp(action, "refresh") && !strncmp(result, "SUCCESS", 7)) {
            unsigned long lastts = vi->getUpdateTs();
            char timebuf[64];
            strcat(result, ", Vector Index refreshed at : ");
#ifdef _WIN32
            time_t t = (time_t)lastts;
            struct tm tm_buf;
            gmtime_s(&tm_buf, &t);
            strftime(timebuf,
                     sizeof(timebuf),
                     "%a %b %d %H:%M:%S %Y\n",
                     &tm_buf);
#else
            time_t t = (time_t)lastts;
            struct tm tm_buf;
            gmtime_r(&t, &tm_buf);
            strftime(timebuf, sizeof(timebuf), "%a %b %d %H:%M:%S %Y\n", &tm_buf);
#endif
            strcat(result, timebuf);
        }

        if (!vi->saveIndex(myvector_index_dir, action)) {
            string why = vi->storageError();
            if (!why.empty())
                snprintf(result, 255, "ERROR: index built but could not be saved: %.190s",
                         why.c_str());
            else
                strcpy(result,
                       "ERROR: index built but could not be saved to disk"
                       " (see the server log)");
        }
        /* Rows the graph refused because it is full (#285): the index is
         * incomplete, so the build must not report SUCCESS. */
        if (unsigned long rejected = vi->getRejectedCount())
            snprintf(result,
                     255,
                     "ERROR: index %.80s is full: %lu rows were not added (its"
                     " size=%d is too small). Rebuild it with a larger size.%s",
                     indexName.c_str(),
                     rejected,
                     vo.getIntOption("size", 0),
                     strstr(result, "could not be saved")
                         ? " It also could not be saved to disk (see the server"
                           " log)."
                         : "");
        /* An insert failed part-way (not a capacity refusal): the graph is
         * unusable and was not saved. This outranks the messages above. */
        if (!vi->isReady())
            snprintf(result,
                     255,
                     "ERROR: index %.80s could not be built: adding a row failed"
                     " (see the server log). The index is not usable; rebuild it.",
                     indexName.c_str());
    }
    return;
}

PLUGIN_EXPORT char* myvector_search_open_udf(UDF_INIT* initid,
                                             UDF_ARGS* args,
                                             char* /* MySQL's 255-byte buffer: too small */,
                                             unsigned long* length,
                                             unsigned char* is_null,
                                             unsigned char*) {
    char* vecid = args->args[0];
    char* details = args->args[1];
    char* pkidcol = args->args[2];
    char* action = args->args[3];
    char* extra = args->args[4];

    MYVEC_LOG_INFO("myvector_search_open() params %s %s %s %s %s",
                   vecid,
                   details,
                   pkidcol,
                   action,
                   extra);

    char* result = initid->ptr;  // MYVECTOR_BUFF_SIZE bytes
    strcpy(result, "SUCCESS");

    myvector_open_index_impl(
        vecid, details, pkidcol, action, extra, result, true);

    *length = strlen(result);
    return result;
}

PLUGIN_EXPORT void myvector_search_open_udf_deinit(UDF_INIT* initid) {
    free(initid->ptr);
    initid->ptr = nullptr;
}

PLUGIN_EXPORT bool myvector_search_save_udf_init(UDF_INIT* initid,
                                                 UDF_ARGS* args,
                                                 char* message) {
    if (args->arg_count != 5) {
        strcpy(message, "Incorrect arguments to MyVector internal UDF.");
        return true;
    }
    /* Not created by the install scripts, but exported: whoever creates it
     * with CREATE FUNCTION ... SONAME makes it callable by every account. */
    if (myvector_refuse_index_admin_udf("myvector_search_save_udf", message))
        return true;
    return false;
}

PLUGIN_EXPORT char* myvector_search_save_udf(UDF_INIT*,
                                             UDF_ARGS* args,
                                             char* result,
                                             unsigned long* length,
                                             unsigned char* is_null,
                                             unsigned char*) {
    char* vecid = args->args[0];
    char* details = args->args[1];
    char* pkidcol = args->args[2];
    char* action = args->args[3];
    char* extra = args->args[4];

    if (!g_indexes.get(vecid)) {
        MYVEC_LOG_ERROR("Index %s is not opened for build/refresh.", vecid);
        strcpy(result, "FAILED");
        *length = 6;  // "FAILED" is 6 characters; 7 would read one byte past the NUL
        return result;
    }

    AbstractVectorIndex* vi = g_indexes.get(vecid);
    if (!vi->saveIndex(myvector_index_dir, action)) {
        strcpy(result, "FAILED");
        *length = 6;
        return result;
    }
    strcpy(result, "SUCCESS");
    *length = 7;
    return result;
}

PLUGIN_EXPORT void myvector_search_save_udf_deinit() {}

PLUGIN_EXPORT bool myvector_search_add_row_udf_init(UDF_INIT* initid,
                                                    UDF_ARGS* args,
                                                    char* message) {
    /* The vector (4th arg) is read by its byte length (args->lengths[3]) in
     * myvector_search_add_row_udf's own length check; coerce to text for the
     * same reason as myvector_ann_set_init's query-vector argument above
     * (review of audit run-1, Slice 3: PR #234). */
    if (args->arg_count >= 4)
        args->arg_type[3] = STRING_RESULT;

    /* Exported but not created by the install scripts, like
     * myvector_search_save_udf: it adds a row to an open index. */
    if (myvector_refuse_index_admin_udf("myvector_search_add_row_udf", message))
        return true;

    char* vecid = args->args[0];
    char* details = args->args[1];

    /* Check if index is open and 'cache' it */
    if (!g_indexes.get(vecid)) {
        MYVEC_LOG_ERROR("Index %s is not opened for update.", vecid);
        return true;
    }

    initid->ptr = (char*)(g_indexes.get(vecid));
    return false;
}

static bool isZeroVector(const FP32* vec, int dim) {
    return MyVectorIsZeroVector(vec, dim);
}

/* UDF : myvector_search_add_row_udf() */
PLUGIN_EXPORT long long myvector_search_add_row_udf(UDF_INIT* initid,
                                                    UDF_ARGS* args,
                                                    char* is_null,
                                                    char* error) {
    char* vecid = args->args[0];
    char* details = args->args[1];

    long long pkid = *((long long*)args->args[2]);
    char* vecval = args->args[3];
    int dims = MyVectorDimFromStorageLength(args->lengths[3]);

    AbstractVectorIndex* vi = (AbstractVectorIndex*)(initid->ptr);
    if (vi) {
        if (args->lengths[3] < MyVectorExpectedVectorBytes(vi)) {
            MYVEC_LOG_ERROR("Vector too short for index (%lu bytes, need %lu)"
                            " (pkid=%lld).", args->lengths[3],
                            MyVectorExpectedVectorBytes(vi), pkid);
            *is_null = 1;
            *error = 1;
            return 0;
        }
        if (vi->isCosineMetric() && isZeroVector((const FP32*)vecval, dims)) {
            MYVEC_LOG_ERROR("Zero-magnitude vector rejected for cosine index"
                            " (pkid=%lld).", pkid);
            *is_null = 1;
            *error = 1;
            return 0;
        }
        vi->insertVector((FP32*)vecval, dims, pkid);
    } else {
        *error = 1;
        return 0;
    }

    return 1; /* 1 row added to index */
}

/* UDF : myvector_search_add_row_udf() */
PLUGIN_EXPORT void myvector_search_add_row_udf_deinit(UDF_INIT* initid) {
    /* build/rebuild/refresh complete - persist the index if it is capable */
    AbstractVectorIndex* vi = (AbstractVectorIndex*)(initid->ptr);

    if (vi) {
        MYVEC_LOG_INFO("Not Saving index %s to disk", vi->getName().c_str());

        // vi->saveIndex(myvector_index_dir);

        MYVEC_LOG_INFO("Not Saving index %s to disk completed",
                       vi->getName().c_str());
    }

    return;
}

PLUGIN_EXPORT bool myvector_is_valid_init(UDF_INIT* initid,
                                          UDF_ARGS* args,
                                          char* message) {
    if (!initid || args->arg_count != 2) {
        strcpy(message,
               "Incorrect arguments to myvector_is_valid(), "
               "Usage : myvector_is_valid(<vector>,<dim>)");
        return true;
    }
    /* The dimension is read as an integer below, whatever type was passed. */
    args->arg_type[1] = INT_RESULT;
    return false;
}

/* myvector_is_valid : Verify vector checksum and dimension */
PLUGIN_EXPORT long long myvector_is_valid(UDF_INIT*,
                                          UDF_ARGS* args,
                                          unsigned char*,
                                          unsigned char*) {
    /* A NULL dimension matches no vector */
    if (!args->args[1]) {
        return 0;
    }
    long long dim = *((long long*)args->args[1]);

    /* A NULL vector OR a zero-dimension vector is not valid */
    if (!args->args[0] ||
        args->lengths[0] < (MYVECTOR_COLUMN_EXTRA_LEN + sizeof(FP32))) {
        return 0;
    }

    int vdim = MyVectorDimFromStorageLength(args->lengths[0]);

    if (vdim != dim) {
        return 0;
    }

#if MYSQL_VERSION_ID >= 90000
    /* A native VECTOR value is the floats alone: there is no metadata and no
       checksum after them (MYVECTOR_COLUMN_EXTRA_LEN is 0), so the length is
       all there is to check. Reading the last float as a checksum made every
       vector invalid here. */
    if (args->lengths[0] % sizeof(FP32) != 0) {
        return 0;
    }
    return 1;
#else
    ha_checksum cksum1;
    char* raw = args->args[0];

    /* Checksum is at the end */
    memcpy((char*)&cksum1,
           &(raw[args->lengths[0] - sizeof(ha_checksum)]),
           sizeof(ha_checksum));
    ha_checksum cksum2 = my_checksum(
        0, (const unsigned char*)raw, args->lengths[0] - sizeof(ha_checksum));
    if (cksum1 != cksum2) {
        MYVEC_LOG_DEBUG(
            "myvector_is_valid checksum failure (%u != %u)", cksum1, cksum2);
        return 0;
    }

    return 1;  // success
#endif
}

PLUGIN_EXPORT void myvector_is_valid_deinit(UDF_INIT*) {}

PLUGIN_EXPORT bool myvector_row_distance_init(UDF_INIT* initid,
                                              UDF_ARGS* args,
                                              char* message) {
    if (!initid || args->arg_count != 1) {
        strcpy(message,
               "Incorrect arguments to myvector_row_distance(), "
               "Usage : myvector_row_distance(idval)");
        return true;
    }
    initid->const_item = 0;
    initid->decimals = 20; /* For some reason, this is explicitly needed here */
    return false;
}

PLUGIN_EXPORT double myvector_row_distance(UDF_INIT*,
                                           UDF_ARGS* args,
                                           char*,
                                           char*) {
    double dist = 99999999999.99;
    KeyTypeInteger idval = *((KeyTypeInteger*)args->args[0]);

    if (tls_distances->size()) {
        if (tls_distances->find(idval) != tls_distances->end())
            dist = (*tls_distances)[idval];
    }

    return dist;
}
PLUGIN_EXPORT void myvector_row_distance_deinit(UDF_INIT*) {}

bool isAfter(const string& binlogfile2,
             const size_t binlogpos2,
             const string& binlogfile1,
             const size_t binlogpos1) {
    return ((binlogfile2 == binlogfile1 && binlogpos2 > binlogpos1) ||
            (binlogfile2 > binlogfile1));
}

void myvector_table_op(const string& dbname,
                       const string& tbname,
                       const string& cname,
                       KeyTypeInteger pkid,
                       vector<unsigned char>& vec,
                       const string& binlogfile,
                       const size_t& binlogpos,
                       bool isDelete,
                       const MyVectorGtid* gtid,
                       bool replay) {
    string vecid = dbname + "." + tbname + "." + cname;
    AbstractVectorIndex* vi = g_indexes.get(vecid);

    if (vi) {
        SharedLockGuard l(vi);
        string binlogfileold;
        size_t binlogposold;

        /* Only online=Y indexes follow the binlog. A registration left from
         * before the column's COMMENT changed to non-online must not update the
         * rebuilt index (#283 review). */
        if (!vi->supportsIncrUpdates())
            return;
        /* The listener is reading again what it has read before, for a
         * follower's catch-up (RFC-005 4.10). An index that goes by position
         * has applied this event, at a position later than the one it was
         * saved with. */
        if (replay && !vi->usesGtids())
            return;
        vi->getLastUpdateCoordinates(binlogfileold, binlogposold);
        /* An index stored in InnoDB decides by the event's transaction (inside
         * onlineInsert/onlineDelete), the others by its binlog position. */
        if (vi->usesGtids() ||
            isAfter(binlogfile, binlogpos, binlogfileold, binlogposold)) {
            if (isDelete) {
                vi->onlineDelete(gtid, pkid);  /// false if the key was not indexed
            } else if (vec.size() < MyVectorExpectedVectorBytes(vi)) {
                /* A plain INSERT/UPDATE with ordinary privilege can write any
                 * byte length to the tracked column; insertVector() has no way
                 * to see vec's real size from the raw pointer it receives, so
                 * this is the only place that can catch an undersized vector
                 * before it causes a fixed-stride OOB read (audit run-1). */
                MYVEC_LOG_WARN("Skipping undersized vector (%zu bytes, need %lu)"
                               " for pkid=%zu, row is in table but not in index.",
                               vec.size(), MyVectorExpectedVectorBytes(vi),
                               (size_t)pkid);
            } else if (vi->isCosineMetric() &&
                isZeroVector(reinterpret_cast<const FP32*>(vec.data()),
                             vi->getDimension())) {
                MYVEC_LOG_WARN("Skipping zero-magnitude vector for cosine index"
                               " (pkid=%zu), row is in table but not in index.",
                               (size_t)pkid);
            } else if (!vi->onlineInsert(gtid, vec.data(), vi->getDimension(), pkid) &&
                       vi->isReady()) {
                /* The graph is full (#285): the row is in the table but not in
                 * the index. Counted and warned like other skipped events. */
                myvector_online_skip(dbname, tbname, OnlineSkipReason::kIndexFull,
                                     "");
            }
        } else {
            MYVEC_LOG_DEBUG("Skipping index update (%s %lu) < (%s %lu).",
                        binlogfile.c_str(),
                        binlogpos,
                        binlogfileold.c_str(),
                        binlogposold);
        }
    }
}

/* Row events skipped by the binlog listener (#205): counted per table and
 * reason, and each (table, reason) logged once, so a busy table cannot flood
 * the error log. Counts live in memory and reset when the server restarts. */
namespace {
struct OnlineSkipStats {
    std::map<OnlineSkipReason, unsigned long long> counts;  // since server start
    std::set<OnlineSkipReason> warned;  // since the index was last built or loaded
};
std::mutex g_online_skip_mutex;
std::map<string, OnlineSkipStats> g_online_skips;  // key: db.table

const char* onlineSkipReasonText(OnlineSkipReason why) {
    switch (why) {
        case OnlineSkipReason::kKeyType:
            return "key column is not an integer";
        case OnlineSkipReason::kRowImage:
            return "binlog_row_image is not FULL";
        case OnlineSkipReason::kColumnCount:
            return "column count does not match the table";
        case OnlineSkipReason::kColumnType:
            return "unreadable column type or truncated event";
        case OnlineSkipReason::kIndexFull:
            return "the index is full (size= reached); rebuild it with a larger size";
    }
    return "unknown";
}
}  // namespace

void myvector_online_skip(const string& db,
                          const string& table,
                          OnlineSkipReason why,
                          const string& detail) {
    bool first;
    {
        std::lock_guard<std::mutex> l(g_online_skip_mutex);
        OnlineSkipStats& st = g_online_skips[db + "." + table];
        st.counts[why]++;
        first = st.warned.insert(why).second;
    }
    if (first)
        MYVEC_LOG_WARN("Online updates for %s.%s: skipping row events (%s%s%s). "
                       "Their changes do not reach the vector index; "
                       "MYVECTOR_INDEX_STATUS counts them.",
                       db.c_str(), table.c_str(), onlineSkipReasonText(why),
                       detail.empty() ? "" : ": ", detail.c_str());
}

void myvector_online_skip_rearm(const string& dbtable) {
    std::lock_guard<std::mutex> l(g_online_skip_mutex);
    auto it = g_online_skips.find(dbtable);
    if (it != g_online_skips.end())
        it->second.warned.clear();
}

string myvector_online_skip_status(const string& dbtable) {
    std::lock_guard<std::mutex> l(g_online_skip_mutex);
    auto it = g_online_skips.find(dbtable);
    if (it == g_online_skips.end())
        return "";
    unsigned long long total = 0;
    std::stringstream reasons;
    for (const auto& rc : it->second.counts) {
        reasons << (total ? ", " : "") << onlineSkipReasonText(rc.first) << ": "
                << rc.second;
        total += rc.second;
    }
    std::stringstream ss;
    ss << "Online events skipped : " << total << " (" << reasons.str() << ")" << endl;
    return ss.str();
}

/* myvector_checkpoint_index() - Incrementally persist a vector index. Check
 * hnswdisk.i for implementation details. This routine is called from the
 * binlog event listener thread at every binlog file rotation. The frequency
 * can be changed in future if needed.
 */
void myvector_checkpoint_index(const string& dbtable,
                               const string& veccol,
                               const string& binlogFile,
                               size_t binlogPos) {
    string vecid = dbtable + "." + veccol;
    AbstractVectorIndex* vi = g_indexes.get(vecid);

    if (vi) {
        SharedLockGuard l(vi);
        string binlogfileold;
        size_t binlogposold;

        /* An index stored in InnoDB is checkpointed on a timer, with the set
         * of transactions it includes: myvector_checkpoint_index_gtids(). */
        if (vi->usesGtids())
            return;
        vi->getLastUpdateCoordinates(binlogfileold, binlogposold);
        MYVEC_LOG_DEBUG("Checkpoint index %s at (%s %lu)\n",
                    vecid.c_str(),
                    binlogFile.c_str(),
                    binlogPos);
        if (isAfter(binlogFile, binlogPos, binlogfileold, binlogposold)) {
            vi->setLastUpdateCoordinates(binlogFile, binlogPos);
            if (!vi->saveIndex(myvector_index_dir, "checkpoint")) {
                // The tracked position was already advanced above so the checkpoint ID
                // embedded in this save attempt was correct; on failure roll it back so
                // isAfter() and the next checkpoint retry from the last position that
                // was actually persisted, instead of silently skipping it forever.
                MYVEC_LOG_ERROR(
                    "Checkpoint save failed for %s at (%s %lu); binlog position not "
                    "persisted, will retry",
                    vecid.c_str(), binlogFile.c_str(), binlogPos);
                vi->setLastUpdateCoordinates(binlogfileold, binlogposold);
            }
        }
    }
}

std::vector<string> myvector_evict_dropped(const string& db,
                                           const string& table,
                                           const string& binlogfile,
                                           size_t binlogpos,
                                           const MyVectorGtid* gtid) {
    /* table empty (DROP DATABASE): every db.<table>.<column> */
    const string prefix = table.empty() ? db + "." : db + "." + table + ".";
    /* Evict an index built before this DROP; keep one built after it, which
     * belongs to a recreated table (this also makes a replay of old binlog
     * events after a restart harmless). Checked atomically with the removal,
     * so a concurrent rebuild is never dropped.
     * - An online storage=innodb index (usesGtids) knows the GTIDs its graph
     *   includes: built before the DROP unless that set includes it (#320).
     * - Any other index, online or not, records the binlog position of its
     *   build (BuildMyVectorIndexSQL); one never built keeps the "never"
     *   sentinel and is left alone. A reloaded index has the position from its
     *   files, or from InnoDB the executed set of its build (#333). Evict by
     *   that position, not by online=Y:
     *   a non-online index of a dropped table would otherwise stay searchable
     *   under a recreated table's name (#288 review). */
    auto builtBeforeDrop = [&](AbstractVectorIndex* vi) {
        if (vi->usesGtids()) {
            /* A follower's index goes when its writer drops it (4.10). */
            if (vi->isFollower())
                return false;
            /* Built before the DROP unless its base set includes the DROP. An
             * index with no base set is being built now, on the new table. */
            MyVectorGtidSet base;
            return vi->getBaseGtids(&base) &&
                   !(gtid != nullptr && gtid->valid() && base.contains(*gtid));
        }
        string builtFile;
        size_t builtPos = 0;
        vi->getLastUpdateCoordinates(builtFile, builtPos);
        if (builtFile == "zzzzzz.bin") {
            /* No position: never built, or reloaded from InnoDB, which keeps
             * the executed set of the build instead (#333). Without that set,
             * or for a DROP with no GTID, the index stays. */
            MyVectorGtidSet built;
            return vi->getBuiltGtids(&built) && gtid != nullptr && gtid->valid() &&
                   !built.contains(*gtid);
        }
        return isAfter(binlogfile, binlogpos, builtFile, builtPos);
    };
    std::vector<string> dropped;
    for (const string& name : g_indexes.names()) {
        if (name.compare(0, prefix.size(), prefix) != 0)
            continue;
        if (g_indexes.closeAndDrop(name, myvector_index_dir, builtBeforeDrop,
                                   /* skipIfBuilding = */ true)) {
            MYVEC_LOG_INFO("Index %s: its table was dropped (binlog %s %zu); "
                           "removed the index.",
                           name.c_str(), binlogfile.c_str(), binlogpos);
            dropped.push_back(name);
        }
    }
    return dropped;
}

bool myvector_online_index_is_open(const string& vecid) {
    AbstractVectorIndex* vi = g_indexes.has(vecid) ? g_indexes.get(vecid) : nullptr;
    if (!vi)
        return false;
    bool online = vi->supportsIncrUpdates();
    vi->unlockShared();  /// taken by get()
    return online;
}

void myvector_gtid_indexes(std::vector<std::pair<string, MyVectorGtidSet>>* out) {
    for (const string& name : g_indexes.names()) {
        AbstractVectorIndex* vi = g_indexes.has(name) ? g_indexes.get(name) : nullptr;
        if (!vi)
            continue;
        SharedLockGuard l(vi);
        MyVectorGtidSet base;
        if (vi->usesGtids() && vi->isReady() && vi->getBaseGtids(&base))
            out->emplace_back(name, base);
    }
}

bool myvector_index_follows(const string& vecid) {
    AbstractVectorIndex* vi = g_indexes.has(vecid) ? g_indexes.get(vecid) : nullptr;
    if (!vi)
        return false;
    SharedLockGuard l(vi);
    return vi->isFollower();
}

bool myvector_catchup_wanted() {
    for (const string& name : g_indexes.names()) {
        AbstractVectorIndex* vi = g_indexes.has(name) ? g_indexes.get(name) : nullptr;
        if (!vi)
            continue;
        SharedLockGuard l(vi);
        if (vi->catchupWanted())
            return true;
    }
    return false;
}

void myvector_catchup_point(const MyVectorGtidSet* applied, std::vector<string>* waiting) {
    for (const string& name : g_indexes.names()) {
        AbstractVectorIndex* vi = g_indexes.has(name) ? g_indexes.get(name) : nullptr;
        if (!vi)
            continue;
        SharedLockGuard l(vi);
        if (vi->catchupPoint(applied) && waiting != nullptr)
            waiting->push_back(name);
    }
}

void myvector_gtid_index_stale(const string& vecid, const string& why,
                               const MyVectorGtidSet& observed) {
    AbstractVectorIndex* vi = g_indexes.has(vecid) ? g_indexes.get(vecid) : nullptr;
    if (!vi)
        return;
    SharedLockGuard l(vi);
    if (vi->usesGtids())
        vi->markStale(why, observed);
}

void myvector_checkpoint_index_gtids(const string& vecid, const MyVectorGtidSet& applied,
                                     bool own_only) {
    AbstractVectorIndex* vi = g_indexes.has(vecid) ? g_indexes.get(vecid) : nullptr;
    if (!vi)
        return;
    SharedLockGuard l(vi);
    if (vi->usesGtids())
        vi->checkpointGtids(applied, own_only);
}

void myvector_finish_checkpoints() { g_indexes.finishCheckpoints(); }

/* MYVECTOR_INDEX_TAKEOVER, first step: see myvector.h. */
std::string myvector_takeover_claim(unsigned long long* claimed, bool* replays_logged) {
    *claimed = 0;
    *replays_logged = false;
    IndexStore* st = myvector_index_store();
    if (st == nullptr)
        return "storage=innodb needs the MyVector component";
    std::string problem, err;
    if (!st->takeover(&problem, claimed, replays_logged, &err))
        return "the index rows could not be taken over: " + err;
    if (problem.empty())
        MYVEC_LOG_INFO("MyVector: MYVECTOR_INDEX_TAKEOVER: this server is now the writer "
                       "of every index stored in replicated mode (%llu row(s) named "
                       "another server).",
                       *claimed);
    return problem;
}

/* MYVECTOR_INDEX_TAKEOVER, last step: see myvector.h. The binlog listener
 * has been started again and has loaded the online indexes as their writer;
 * the others, and any the listener does not serve, are loaded here. */
void myvector_takeover_report(bool replays_logged, TakeoverListener listener,
                              std::vector<std::string>* lines) {
    lines->clear();
    IndexStore* st = myvector_index_store();
    if (st == nullptr)
        return;
    std::vector<IndexStore::Followed> rows;
    std::string err;
    if (!st->followState(&rows, &err)) {
        lines->push_back("the indexes could not be listed (" + err +
                         "); see MYVECTOR_INDEX_STATUS for each");
        return;
    }
    const char* rebuild_hint =
        replays_logged ? ""
                       : " (log_replica_updates is OFF here: what replication brought is "
                         "not in this server's binary logs)";
    for (const IndexStore::Followed& row : rows) {
        if (row.format != 2 || row.state == IndexStore::RowState::Dropped)
            continue;
        if (row.state == IndexStore::RowState::MigratingToFile) {
            lines->push_back(row.name + ": a move to files is under way: its stored copy "
                                        "is kept until " +
                             myvector_kept_until(row.time_epoch) + " for the replicas");
            continue;
        }
        if (row.state != IndexStore::RowState::Active) {
            lines->push_back(row.name + ": a migration is under way: call "
                                        "MYVECTOR_INDEX_MIGRATE to finish it");
            continue;
        }
        if (!g_indexes.has(row.name)) {
            /* Never opened on this server: as MYVECTOR_INDEX_LOAD does. */
            std::vector<char> vecid(row.name.begin(), row.name.end());
            vecid.push_back('\0');
            char empty[8] = "", action[8] = "load";
            char result[MYVECTOR_BUFF_SIZE] = "";
            myvector_open_index_impl(vecid.data(), empty, empty, action, empty, result, true);
            if (result[0] != '\0') {
                /* An online index the starting listener has not reached is
                 * refused here ("load the index again in a moment") and is
                 * the listener's to load: reported below as not resumed yet. */
                /* Only that refusal: any other error (options the store
                 * rejects, say) is one the listener would get as well. */
                bool listeners = false;
                if (listener == TakeoverListener::kStarting &&
                    strstr(result, "again in a moment") != nullptr &&
                    g_indexes.has(row.name)) {
                    AbstractVectorIndex* opened = g_indexes.get(row.name);
                    SharedLockGuard lo(opened);
                    listeners = opened && opened->usesGtids();
                }
                if (!listeners) {
                    lines->push_back(row.name + ": needs MYVECTOR_INDEX_BUILD: " + result +
                                     rebuild_hint);
                    continue;
                }
            }
        }
        AbstractVectorIndex* vi = g_indexes.has(row.name) ? g_indexes.get(row.name) : nullptr;
        if (!vi) {
            lines->push_back(row.name + ": needs MYVECTOR_INDEX_BUILD: it is not open here");
            continue;
        }
        SharedLockGuard l(vi);
        if (vi->usesGtids() && listener == TakeoverListener::kStarting) {
            /* The listener thread is alive and has not reached this index or
             * its stream yet (large indexes take longer than the wait): it
             * loads the index itself. Loading it here as well, or calling it
             * lost, would both be wrong. */
            /* A load that already failed is said too: the listener may have
             * been at this index and gone on, and waiting does not mend it. */
            std::string failed = vi->storageError();
            if (failed.find("again in a moment") != std::string::npos)
                failed.clear();  // the refusal of the open above, not a failure
            lines->push_back(row.name + ": not resumed yet: the binlog listener is still "
                             "starting (loading the online indexes, or waiting for the "
                             "server). See MYVECTOR_INDEX_STATUS and the error log" +
                             (failed.empty() ? std::string()
                                             : ". Its last load failed: " + failed));
            continue;
        }
        if (vi->isFollower())
            vi->loadIndex(myvector_index_dir, true);  // the row names this server now
        const std::string at = vi->storedAt();
        if (vi->isFollower() || at.empty()) {
            std::string why = vi->storageError();
            lines->push_back(row.name + ": needs MYVECTOR_INDEX_BUILD: " +
                             (why.empty() ? std::string("it could not be loaded") : why) +
                             (vi->usesGtids() ? rebuild_hint : ""));
        } else if (vi->usesGtids() && listener != TakeoverListener::kStreaming) {
            /* Loaded, but nothing brings it up to date. */
            lines->push_back(row.name + ": needs MYVECTOR_INDEX_BUILD: online index updates "
                             "are off on this server: the binlog listener is not running "
                             "(the error log says why)");
        } else if (vi->usesGtids()) {
            lines->push_back(row.name + ": resumed from " + at);
        } else {
            lines->push_back(row.name + ": writer, not online (" + at + ")");
        }
    }
    if (lines->empty())
        lines->push_back("no index is stored in replicated mode");
}

/* myvector_follow_stored_indexes - one poll of a server in replicated mode
 * (RFC-005 4.10): load, bring up to date or unload every index another server
 * writes. Called once a second by the component's follower thread, and by
 * nothing else. */
void myvector_follow_stored_indexes(int wait_timeout_sec) {
    IndexStore* st = myvector_index_store();
    if (st == nullptr || !st->replicated())
        return;
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next_check;
    static std::string logged_problem, logged_warning, logged_read;
    static std::map<string, Clock::time_point> next_open;
    static std::map<string, string> logged_open;
    /* The generation of a kept row this server writes that the poll tried
     * and failed to open (expiry below). */
    static std::map<string, unsigned long long> failed_kept;
    const Clock::time_point now = Clock::now();

    /* The requirements can change while the server runs (a filter added, the
     * applier's settings changed): asked again every half minute. */
    if (now >= next_check) {
        std::string problem, warning, check_err;
        static Clock::time_point unchecked_since;
        static bool unchecked = false;
        if (!st->followerProblem(&problem, &warning, &check_err)) {
            /* Not found out (the server is still starting, as a rule): asked
             * again at once, and nothing is followed on a guess. */
            if (!unchecked) {
                unchecked = true;
                unchecked_since = now;
            }
            if (now - unchecked_since < std::chrono::seconds(30))
                return;
            problem = "the replication settings could not be checked (" + check_err + ")";
        } else {
            unchecked = false;
        }
        next_check = now + std::chrono::seconds(unchecked ? 5 : 30);
        {
            std::lock_guard<std::mutex> l(g_follow_problem_mutex);
            g_follow_problem = problem;
        }
        if (problem != logged_problem) {
            if (!problem.empty())
                MYVEC_LOG_ERROR("MyVector: not following the indexes other servers write "
                                "(myvector_index_replication): %s.",
                                problem.c_str());
            else
                MYVEC_LOG_INFO("MyVector: following the indexes other servers write again.");
            logged_problem = problem;
        }
        if (warning != logged_warning) {
            if (!warning.empty())
                MYVEC_LOG_WARN("MyVector: %s.", warning.c_str());
            logged_warning = warning;
        }
    }
    /* innodb -> file, step 4 (4.11): the copies this server kept for the
     * replicas long enough are removed. The rows and the database's clock
     * decide, so a restart or a takeover changes nothing. Called after the
     * rows below were looked at, so that an index this server has no files
     * of yet is opened (and written to its files) first. */
    auto expire = [&]() {
        static Clock::time_point next_expiry;
        static std::string logged_expiry;
        static std::set<std::string> logged_held;
        static int failed_expiry = 0;
        if (now >= next_expiry) {
            next_expiry = now + std::chrono::seconds(10);
            std::vector<std::string> gone, held;
            std::string eerr;
            /* Not while this server has no files of the index: the copy is
             * then the only one it has (it took the index over before it
             * had written them, and the poll is doing that). Unless twice
             * the time has passed and the poll could not open the index
             * (its table is gone, say): failed_kept has the generation it
             * tried and failed to open. */
            auto removable = [](const std::string& name, unsigned long long generation,
                                bool overdue) {
                /* A build deletes the files before it has written new ones. */
                if (g_indexes.building(name))
                    return false;
                return myvector_has_export(myvector_index_dir, name, generation) ||
                       (overdue && !g_indexes.has(name) && failed_kept.count(name) != 0 &&
                        failed_kept[name] == generation);
            };
            if (!st->expireToFile(g_migration_retain_seconds.load(), removable, &gone, &held,
                                  &eerr)) {
                /* Once is nothing (a server that is still starting). */
                if (++failed_expiry > 1 && eerr != logged_expiry) {
                    MYVEC_LOG_WARN("MyVector: the stored copies of indexes moved to files "
                                   "could not be checked or removed (%s); trying again.",
                                   eerr.c_str());
                    logged_expiry = eerr;
                }
            } else {
                failed_expiry = 0;
                logged_expiry.clear();
            }
            for (const std::string& name : gone) {
                failed_kept.erase(name);
                MYVEC_LOG_INFO("Index %s: the copy kept in InnoDB after its move to files "
                               "is removed (myvector_migration_retain_seconds = %lld).",
                               name.c_str(), g_migration_retain_seconds.load());
                logged_held.erase(name);
                /* Said here too: the poll below may not get to it. */
                AbstractVectorIndex* vi = g_indexes.has(name) ? g_indexes.get(name) : nullptr;
                if (vi) {
                    SharedLockGuard l(vi);
                    vi->noteStoredCopyKept(0);
                }
            }
            for (const std::string& name : held)
                if (logged_held.insert(name).second)
                    MYVEC_LOG_WARN("Index %s: its copy in InnoDB is kept longer than "
                                   "myvector_migration_retain_seconds: this server has no "
                                   "files of the index yet, and writes them first "
                                   "(MYVECTOR_INDEX_STATUS says why if it can't).",
                                   name.c_str());
        }
        };
    if (!myvector_follow_problem().empty()) {
        expire();
        return;  // what is loaded keeps serving the checkpoint it is at
    }

    std::vector<IndexStore::Followed> rows;
    std::string err;
    if (!st->followState(&rows, &err)) {
        if (err != logged_read)
            MYVEC_LOG_WARN("MyVector: myvector.index_meta could not be read to follow "
                           "other servers' indexes (%s); trying again.",
                           err.c_str());
        logged_read = err;
        return;
    }
    logged_read.clear();
    static std::map<string, Clock::time_point> next_note, next_move;
    /* Read the column's comment again, as a load does: it may name another
     * storage than the index last saw (a move on the writer, 4.11). At most
     * every half minute for one index. */
    auto reread = [&](const string& name) {
        auto due = next_note.find(name);
        if (due != next_note.end() && now < due->second)
            return;
        next_note[name] = now + std::chrono::seconds(30);
        std::vector<char> vecid(name.begin(), name.end());
        vecid.push_back('\0');
        char empty[8] = "", action[8] = "note";
        char result[MYVECTOR_BUFF_SIZE] = "";
        myvector_open_index_impl(vecid.data(), empty, empty, action, empty, result, true);
    };
    for (const IndexStore::Followed& row : rows) {
        if (row.writer) {
            /* A row this server writes that is kept after a move to files
             * (4.11): said in MYVECTOR_INDEX_STATUS. If the index here is
             * still on InnoDB (this server took it over before it had
             * exported), a load moves it to this server's files. */
            if (row.format != 2)
                continue;
            const bool kept = row.state == IndexStore::RowState::MigratingToFile;
            if (!g_indexes.has(row.name)) {
                /* Not open here, and no files of this server's for it: the
                 * copy is all it has (it took the index over before it had
                 * written them, and was restarted). Opened as
                 * MYVECTOR_INDEX_LOAD does, which moves it to files. With
                 * files it is loaded when it is asked for, as ever. */
                if (!kept ||
                    myvector_has_export(myvector_index_dir, row.name, row.generation))
                    continue;
                auto due = next_open.find(row.name);
                if (due != next_open.end() && now < due->second)
                    continue;
                std::vector<char> vecid(row.name.begin(), row.name.end());
                vecid.push_back('\0');
                char empty[8] = "", action[8] = "load";
                char result[MYVECTOR_BUFF_SIZE] = "";
                myvector_open_index_impl(vecid.data(), empty, empty, action, empty, result,
                                         true);
                if (result[0] == '\0') {
                    next_open.erase(row.name);
                    logged_open.erase(row.name);
                    failed_kept.erase(row.name);
                    continue;
                }
                next_open[row.name] = now + std::chrono::seconds(30);
                failed_kept[row.name] = row.generation;
                if (logged_open[row.name] != result) {
                    MYVEC_LOG_WARN("Index %s: its copy in InnoDB is kept after a move to "
                                   "files, and this server has no files of it; it could "
                                   "not be opened to write them: %s",
                                   row.name.c_str(), result);
                    logged_open[row.name] = result;
                }
                continue;
            }
            bool note = false;
            {
                AbstractVectorIndex* vi = g_indexes.get(row.name);
                if (!vi)
                    continue;
                SharedLockGuard l(vi);
                note = kept && vi->followWantsComment(row);
            }
            if (note)
                reread(row.name);
            if (!g_indexes.has(row.name))
                continue;
            AbstractVectorIndex* vi = g_indexes.get(row.name);
            if (!vi)
                continue;
            SharedLockGuard l(vi);
            if (!vi->noteStoredCopyKept(kept ? std::max(1LL, row.time_epoch) : 0)) {
                next_move.erase(row.name);
                continue;
            }
            /* Nothing loaded (the load that opened it failed), and no files
             * of this server's: the copy is all it has. With files it is
             * loaded when it is asked for, as ever. */
            const bool unloaded = !vi->isReady();
            if (unloaded &&
                myvector_has_export(myvector_index_dir, row.name, row.generation)) {
                next_move.erase(row.name);
                continue;
            }
            auto due = next_move.find(row.name);
            if (due != next_move.end() && now < due->second)
                continue;
            next_move[row.name] = now + std::chrono::seconds(30);
            if (!vi->loadIndex(myvector_index_dir, true))
                MYVEC_LOG_WARN("Index %s: %s after its move to files, and could not be "
                               "%s (see above); trying again.",
                               row.name.c_str(),
                               unloaded ? "it is not loaded here" : "it is still on InnoDB here",
                               unloaded ? "loaded from the copy kept in InnoDB"
                                        : "moved to this server's files");
            continue;
        }
        if (g_indexes.has(row.name)) {
            /* The column's comment, as this server last read it, names the
             * other storage than the writer's row implies: it has changed,
             * or is about to (4.11). */
            bool note = false;
            {
                AbstractVectorIndex* vi = g_indexes.get(row.name);
                if (!vi)
                    continue;
                SharedLockGuard l(vi);
                note = vi->followWantsComment(row);
                vi->noteStoredCopyKept(0);  // not this server's row
            }
            if (note)
                reread(row.name);
            else
                next_note.erase(row.name);
            if (!g_indexes.has(row.name))
                continue;
            AbstractVectorIndex* vi = g_indexes.get(row.name);
            if (!vi)
                continue;
            SharedLockGuard l(vi);
            vi->followStored(row, myvector_index_dir, wait_timeout_sec);
            continue;
        }
        /* An index this server has not opened: the writer built it since the
         * server started. Opened as MYVECTOR_INDEX_LOAD does, which reads the
         * column's comment with the account in myvector.cnf. */
        if ((row.state != IndexStore::RowState::Active &&
             row.state != IndexStore::RowState::MigratingToFile) ||
            row.format != 2)
            continue;
        auto due = next_open.find(row.name);
        if (due != next_open.end() && now < due->second)
            continue;
        std::vector<char> vecid(row.name.begin(), row.name.end());
        vecid.push_back('\0');
        char empty[8] = "", action[8] = "load";
        char result[MYVECTOR_BUFF_SIZE] = "";
        myvector_open_index_impl(vecid.data(), empty, empty, action, empty, result, true);
        if (result[0] == '\0') {
            next_open.erase(row.name);
            logged_open.erase(row.name);
            continue;
        }
        next_open[row.name] = now + std::chrono::seconds(30);
        if (logged_open[row.name] != result) {
            MYVEC_LOG_WARN("Index %s: its writer %s stored it, but it could not be opened "
                           "here: %s",
                           row.name.c_str(), row.writer_uuid.c_str(), result);
            logged_open[row.name] = result;
        }
    }
    expire();
}

bool myvector_migrations_wanted() {
    for (const string& name : g_indexes.names()) {
        AbstractVectorIndex* vi = g_indexes.has(name) ? g_indexes.get(name) : nullptr;
        if (!vi)
            continue;
        SharedLockGuard l(vi);
        if (vi->migrationWanted())
            return true;
    }
    return false;
}

void myvector_serve_migrations(const MyVectorListenerPoint& at) {
    for (const string& name : g_indexes.names()) {
        AbstractVectorIndex* vi = g_indexes.has(name) ? g_indexes.get(name) : nullptr;
        if (!vi)
            continue;
        SharedLockGuard l(vi);
        if (vi->migrationWanted())
            vi->serveMigration(at, myvector_index_dir);
    }
}

string myvector_find_earliest_binlog_file() {
    return g_indexes.FindEarliestBinlogFile();
}

bool myvector_find_earliest_checkpoint(string& binlogfile, size_t& binlogpos) {
    return g_indexes.FindEarliestCheckpoint(binlogfile, binlogpos);
}
/* end of myvector.cc */

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
