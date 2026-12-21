#include "myvector_udf_service.h"
#include "myvector_binlog_service.h"
#include <mysql/components/services/mysql_runtime_error_service.h>
#if __has_include(<mysqld_error.h>)
#include <mysqld_error.h>
#endif
#ifndef ER_UDF_ERROR
#define ER_UDF_ERROR 3200  // "%s UDF failed; %s" (fixed number since MySQL 8.0)
#endif
#include <cstdarg>

/* Fail the whole statement from a UDF's row function, with a message. Setting
 * *error alone makes MySQL return NULL for this row and every later row of the
 * statement, without saying why (#170). */
static void myvector_udf_fail(const char* fn, const char* fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    mysql_error_service_printf(ER_UDF_ERROR, 0, fn, msg);
}

/* Defined in myvector_component.cc, which holds the required services. */
bool myvector_current_user_has_global_grant(const char* priv);
#include <mysql/components/services/udf_metadata.h>
#include <mysql/components/services/udf_registration.h>
#include <mysql/udf_registration_types.h>
#include <mysql/plugin.h>
#include <mysql/service_mysql_alloc.h>
#include <mysql/service_plugin_registry.h>

#ifndef MYSQL_ERRMSG_SIZE
#define MYSQL_ERRMSG_SIZE 512
#endif

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <iomanip>
#include <list>
#include <memory>
#include <mutex>
#include <queue>
#include <regex>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// hnswdisk.i uses unqualified 'string' and logging macros; provide them here
// before the include so it compiles in the component context.
using std::string;
#include "myvector_log.h"

#include "hnswdisk.h"
#include "hnswlib.h"
#include "my_checksum.h"
#include "myvector.h"
#include "myvector_errors.h"
#include "myvectorutils.h"

// Forward declarations for functions/variables used by UDFs
extern SERVICE_TYPE(mysql_udf_metadata)* myvector_component_udf_metadata;
extern char* myvector_index_dir;
extern long myvector_feature_level;

extern const std::set<std::string> MYVECTOR_INDEX_TYPES;
// tls_distances_map/tls_distances: static thread_local in myvector.cc (internal
// linkage) — define a separate copy for this TU.
static thread_local std::unordered_map<KeyTypeInteger, double> tls_distances_map;
static thread_local std::unordered_map<KeyTypeInteger, double>* tls_distances = &tls_distances_map;

// MYVECTOR_* constants are static const in myvector.cc (internal linkage) and
// cannot be extern'd.  Define them locally with the same values.
static const unsigned int MYVECTOR_VERSION_V1 = 0x01;
static const unsigned int MYVECTOR_VECTOR_FP32 = 0x01;
static const unsigned int MYVECTOR_VECTOR_FP16 = 0x02;
static const unsigned int MYVECTOR_VECTOR_BV   = 0x04;
#define MYVECTOR_V1_FP32_METADATA ((MYVECTOR_VECTOR_FP32 << 8) | MYVECTOR_VERSION_V1)
#define MYVECTOR_V1_BV_METADATA   ((MYVECTOR_VECTOR_BV   << 8) | MYVECTOR_VERSION_V1)

static const unsigned int MYVECTOR_CONSTRUCT_MAX_LEN        = 128000;
static const unsigned int MYVECTOR_DISPLAY_MAX_LEN          = 128000;
static const unsigned int MYVECTOR_DISPLAY_DEF_PREC         = 7;
#if MYSQL_VERSION_ID >= 90000
static const unsigned int MYVECTOR_COLUMN_EXTRA_LEN         = 0;
#else
static const unsigned int MYVECTOR_COLUMN_EXTRA_LEN         = 8;
#endif
static const unsigned int MYVECTOR_DEFAULT_ANN_RETURN_COUNT = 10;
static const unsigned int MYVECTOR_MAX_ANN_RETURN_COUNT     = 10000;

/* Max ef_search a caller can request for myvector_ann_set(). Unlike nn (just
 * above), nothing bounded this before: ef gates searchBaseLayerST's two
 * candidate-queue size limits, so an arbitrarily large value makes both
 * structurally unreachable and the HNSW graph walk degrades to visiting every
 * reachable node for a single query (audit run-1, Slice 5). */
static const unsigned int MYVECTOR_MAX_EF_SEARCH            = 10000;

/* Buffer for the myvector_ann_set() result: up to MYVECTOR_MAX_ANN_RETURN_COUNT
 * keys of up to 20 digits, a comma after each, the brackets and a NUL.
 */
static const unsigned int MYVECTOR_ANN_SET_MAX_LEN =
    MYVECTOR_MAX_ANN_RETURN_COUNT * 21 + 3;

// Helper functions mirror inline definitions in myvector.cc; defined here
// because inline functions also have internal linkage and cannot be extern'd.
static inline int MyVectorStorageLength(int dim) {
    return (dim * static_cast<int>(sizeof(FP32))) + static_cast<int>(MYVECTOR_COLUMN_EXTRA_LEN);
}
static inline int MyVectorDimFromStorageLength(int length) {
    return (length - static_cast<int>(MYVECTOR_COLUMN_EXTRA_LEN)) / static_cast<int>(sizeof(FP32));
}
static inline int MyVectorBVStorageLength(int dim) {
    return (dim / 8) + static_cast<int>(MYVECTOR_COLUMN_EXTRA_LEN);
}
static inline int MyVectorBVDimFromStorageLength(int length) {
    return (length - static_cast<int>(MYVECTOR_COLUMN_EXTRA_LEN)) * 8;
}

extern double computeL2Distance(const FP32* __restrict v1, const FP32* __restrict v2, int dim);
extern double computeIPDistance(const FP32* __restrict v1, const FP32* __restrict v2, int dim);
extern double computeCosineDistance(const FP32* __restrict v1, const FP32* __restrict v2, int dim);
extern float computeCosineDistanceFn(const void* __restrict v1, const void* __restrict v2, const void* __restrict qty_ptr);
extern float HammingDistanceFn(const void* __restrict pVect1, const void* __restrict pVect2, const void* __restrict qty_ptr);

extern char* latin1;

// AbstractVectorIndex, VectorIndexCollection and related globals
extern VectorIndexCollection g_indexes;

#define SET_UDF_ERROR_AND_RETURN(...) \
    do { \
        MYVEC_LOG_ERROR(__VA_ARGS__); \
        *error = 1; \
        return (result); \
    } while (0)

/** On success returns false and sets initid->ptr. On allocation failure sets message and returns true. */
static bool myvector_alloc_init_ptr(UDF_INIT* initid, size_t size, char* message) {
    void* p = malloc(size);
    if (!p) {
        snprintf(message, MYSQL_ERRMSG_SIZE, "myvector UDF init: allocation failed");
        return true;  // failure
    }
    initid->ptr = (char*)p;
    return false;  // success
}

namespace myvector_component {

// UDF: myvector_ann_set
bool myvector_ann_set_init(UDF_INIT* initid, UDF_ARGS* args, char* message) {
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

    if (!args->args[0]) {
        snprintf(message, MYSQL_ERRMSG_SIZE, "Index column not provided");
        return true;
    }
    char* col = (char*)args->args[0];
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
    if (myvector_alloc_init_ptr(initid, initid->max_length, message))
        return true;
    if (myvector_component_udf_metadata)
        myvector_component_udf_metadata->result_set(initid, "charset", latin1);

    tls_distances->clear();

    return false;
}

void myvector_ann_set_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
    tls_distances->clear();
}

char* myvector_ann_set(UDF_INIT* initid,
                                     UDF_ARGS* args,
                                     char* result,
                                     unsigned long* length,
                                     unsigned char* is_null,
                                     unsigned char* error) {
    char* col = (char*)args->args[0];
    char* idcol = (char*)args->args[1];
    FP32* searchvec = (FP32*)args->args[2];
    const char* searchoptions = nullptr;

    if (!col || !idcol || !searchvec) {
        *error = 1;
        *is_null = 1;
        return initid->ptr;
    }

    if (args->arg_count >= 4)
        searchoptions = (char*)args->args[3];

    /* Optional 5th arg: keys of the rows that may be returned (filtered
     * search). NULL (no matching rows) returns an empty set.
     */
    std::unordered_set<KeyTypeInteger> allowed;
    bool filtered = (args->arg_count == 5);
    if (filtered && args->args[4] &&
        !parseKeyList(args->args[4], args->lengths[4], allowed)) {
        *error = 1;
        *is_null = 1;
        return initid->ptr;
    }

    int nn = MYVECTOR_DEFAULT_ANN_RETURN_COUNT;
    int ef_search = 0;
    if (args->arg_count >= 4 && searchoptions && args->lengths[3]) {
        MyVectorOptions vo(searchoptions);

        nn = vo.getIntOption("nn", MYVECTOR_DEFAULT_ANN_RETURN_COUNT);
        if (nn <= 0)
            nn = MYVECTOR_DEFAULT_ANN_RETURN_COUNT;

        nn = std::min((const unsigned int)nn, MYVECTOR_MAX_ANN_RETURN_COUNT);

        ef_search = vo.getIntOption("ef_search", 0);
        if (ef_search > 0)
            ef_search = std::min((const unsigned int)ef_search, MYVECTOR_MAX_EF_SEARCH);
    }

    AbstractVectorIndex* vi = g_indexes.get(col);
    if (!vi) {
        *error = 1;
        *is_null = 1;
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
        MYVEC_LOG_ERROR("myvector_ann_set: query vector is %lu bytes, index "
                        "'%s' requires %lu.",
                        args->lengths[2], col, expected_bytes);
        *error = 1;
        *is_null = 1;
        return initid->ptr;
    }

    std::stringstream ss;
    if (searchvec) {
        std::vector<KeyTypeInteger> result_keys;
        /* ef_search is passed per call: storing it on the shared index raced
         * with concurrent searches and stuck for later queries (#165). */
        if ((!filtered || !allowed.empty()) &&
            !vi->searchVectorNN(searchvec, vi->getDimension(), result_keys, nn,
                                filtered ? &allowed : nullptr, ef_search)) {
            /* the graph went away after init, e.g. a failed reload (#265) */
            MYVEC_LOG_ERROR("myvector_ann_set: index '%s' is not loaded.", col);
            *error = 1;
            *is_null = 1;
            return initid->ptr;
        }

        ss << "[";
        for (size_t i = 0; i < result_keys.size(); i++) {
            if (i)
                ss << ",";
            ss << result_keys[i];
        }
        ss << "]";
    } else {
        *is_null = 1;
        *error = 1;
    }

    size_t out_len = ss.str().size();
    size_t max_copy = (initid->max_length > 0) ? (size_t)(initid->max_length - 1) : 0;
    if (out_len > max_copy)
        out_len = max_copy;
    result = (char*)initid->ptr;
    if (out_len > 0)
        memcpy(result, ss.str().c_str(), out_len);
    result[out_len] = '\0';
    *length = out_len;
    return result;
}

// UDF: myvector_construct_bv
int SQFloatVectorToBinaryVector(FP32* fvec, unsigned long* ivec, int dim) {
    size_t byte_len = (dim + BITS_PER_BYTE - 1) / BITS_PER_BYTE;
    memset(ivec, 0, byte_len);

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
    if ((dim % 64) != 0) {
        unsigned int shift = 64 - (dim % 64);
        elem = elem << shift;
        ivec[idx] = elem;
        idx++;
    }
    return static_cast<int>(idx * sizeof(unsigned long));
}

char* myvector_construct_bv(const std::string& srctype,
                            char* src,
                            char* dst,
                            unsigned long srclen,
                            unsigned long dst_len,
                            unsigned long* length,
                            unsigned char* is_null,
                            unsigned char* error) {
    int retlen = 0;

#if MYSQL_VERSION_ID < 90000
    const unsigned long trailer_size =
        sizeof(unsigned int) + sizeof(ha_checksum);
#else
    const unsigned long trailer_size = 0;
#endif
    const unsigned long max_vector_len =
        (dst_len > trailer_size) ? (dst_len - trailer_size) : 0;

    if (srctype == "bv") {
        if (srclen > max_vector_len) {
            *error = 1;
            return nullptr;
        }
        memcpy(
            dst, src, srclen);  // src is bytes representing the binary vector
        retlen = srclen;
    } else if (srctype == "float") {
        int dim = MyVectorDimFromStorageLength(srclen);
        /* Validate the predicted output size BEFORE calling
         * SQFloatVectorToBinaryVector, not after: that function writes
         * directly into dst (including an unconditional memset sized from
         * dim) with no capacity parameter of its own, so checking retlen
         * afterward cannot prevent an overflow that already happened. Also
         * reject dim <= 0 outright -- SQFloatVectorToBinaryVector's own
         * memset(ivec, 0, (dim + BITS_PER_BYTE - 1) / BITS_PER_BYTE) mixes a
         * signed dim with the unsigned BITS_PER_BYTE constant, so a negative
         * dim does not reliably behave like a small/zero one (review of
         * audit run-1, Slice 3: PR #234). */
        if (dim <= 0) {
            *error = 1;
            return nullptr;
        }
        unsigned long predicted_bytes =
            (((unsigned long)dim + 63) / 64) * sizeof(unsigned long);
        if (predicted_bytes > max_vector_len) {
            *error = 1;
            return nullptr;
        }
        retlen =
            SQFloatVectorToBinaryVector((FP32*)src, (unsigned long*)dst, dim);
        if ((unsigned long)retlen > max_vector_len) {
            *error = 1;
            return nullptr;
        }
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
            size_t len = (size_t)(ptr - p1);
            /* A legitimate 0-255 byte-value token never needs anywhere close
             * to 63 characters; reject instead of silently truncating and
             * parsing whatever is left -- e.g. truncating "...0005" (63
             * zeroes then a 5) to its leading zeroes changes the stored byte
             * from 5 to 0 without ever setting *error (review of audit run-1,
             * Slice 3: PR #234). */
            if (len >= sizeof(buff)) {
                MYVEC_LOG_ERROR("Byte-value token too long (max %zu characters).",
                                sizeof(buff) - 1);
                *error = 1;
                break;
            }
            memcpy(buff, p1, len);
            buff[len] = '\0';

            if (retlen >= max_vector_len) {
                *error = 1;
                break;
            }
            char* endptr = nullptr;
            errno = 0;
            long val = strtol(buff, &endptr, 10);
            if (endptr == buff || *endptr != '\0' || errno == ERANGE ||
                val < 0 || val > 255) {
                *error = 1;
                break;
            }
            dst[retlen] = (unsigned char)val;
            retlen += sizeof(unsigned char);
        }  // while
        if (ptr < end && *ptr == endch)
            closed = true;
        if (!closed && !*error)
            *error = 1;
    }  // else

#if MYSQL_VERSION_ID < 90000
    if (retlen + trailer_size > dst_len) {
        *error = 1;
        return nullptr;
    }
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

// UDF: myvector_construct
//
// Convert one input (string / float / binary) into the stored "myvector"
// representation. Writes into retvec (capacity retvec_cap) and sets *retlen_out.
// Returns true on success. Factored out of myvector_construct() so the same
// conversion can run once in _init when every argument is constant (#214) and
// per row otherwise -- mirrors the plugin's myvector_construct_do_convert.
static bool myvector_construct_do_convert(char* ptr,
                                          unsigned long ptrlen,
                                          const char* opt,
                                          unsigned long optlen,
                                          char* retvec,
                                          unsigned long retvec_cap,
                                          unsigned long* retlen_out,
                                          unsigned char* is_null,
                                          unsigned char* error) {
    /* Bytes appended after the vector below (metadata + checksum on < 9.0,
     * none on >= 9.0). Reserve exactly these, so capacity checks neither
     * overflow the buffer nor reject a valid max-size vector per version. */
#if MYSQL_VERSION_ID < 90000
    const unsigned long trailer = sizeof(unsigned int) + sizeof(ha_checksum);
#else
    const unsigned long trailer = 0;
#endif

    bool skipConvert = false;
    if (!opt || !optlen)
        opt = "i=string,o=float";
    else {
        MyVectorOptions vo(string(opt, optlen));

        if (vo.getOption("i") == "float" && vo.getOption("o") == "float")
            skipConvert = true;

        if (vo.getOption("o") == "bv") {
            unsigned long bvlen = 0;
            char* r = myvector_construct_bv(vo.getOption("i"), ptr, retvec, ptrlen,
                                            retvec_cap, &bvlen, is_null, error);
            if (!r || *error)
                return false;
            *retlen_out = bvlen;
            return true;
        }
    }  // else opt

    int retlen = 0;
    if (skipConvert) {
        if ((ptrlen % sizeof(FP32)) != 0) {
            MYVEC_LOG_ERROR("Input vector is malformed, length not a "
                            "multiple of sizeof(float) %lu.", ptrlen);
            *error = 1;
            return false;
        }
        if (ptrlen + trailer > retvec_cap) {  // would overflow the result buffer
            MYVEC_LOG_ERROR("Input vector too large: %lu bytes, max %lu.",
                            ptrlen, retvec_cap - trailer);
            *error = 1;
            return false;
        }
        memcpy(retvec, ptr, ptrlen);
        retlen = ptrlen;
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
            size_t len = (size_t)(p - p1);
            /* A legitimate float literal never needs anywhere close to 63
             * characters; reject instead of silently truncating and parsing
             * whatever garbage is left -- atof() on a truncated giant digit
             * string can overflow to +-Inf with *error left at 0 (success),
             * corrupting later distance ranking instead of failing loudly
             * (review of audit run-1, Slice 3: PR #234). */
            if (len >= sizeof(buff)) {
                MYVEC_LOG_ERROR("Numeric token too long (max %zu characters).",
                                sizeof(buff) - 1);
                *error = 1;
                return false;
            }
            memcpy(buff, p1, len);
            buff[len] = '\0';

            FP32 fval = atof(buff);
            if (retlen + sizeof(FP32) + trailer > retvec_cap) {  // leave room for the trailer
                *error = 1;
                return false;
            }
            memcpy(&retvec[retlen], &fval, sizeof(FP32));
            retlen += sizeof(FP32);
        }  // while
        if (p < end && *p == endch)
            closed = true;
        if (!closed) {
            MYVEC_LOG_ERROR("Input vector is missing a closing delimiter.");
            *error = 1;
            return false;
        }
    }

#if MYSQL_VERSION_ID < 90000
    unsigned int metadata = MYVECTOR_V1_FP32_METADATA;
    memcpy(&retvec[retlen], &metadata, sizeof(metadata));
    retlen += sizeof(metadata);

    ha_checksum cksum = my_checksum(0, (const unsigned char*)retvec, retlen);
    memcpy(&retvec[retlen], &cksum, sizeof(cksum));
    retlen += sizeof(cksum);
#endif
    *retlen_out = retlen;
    return true;
}

/* Header kept at the front of initid->ptr, before the result buffer.
 * The vector itself is converted once and reused when all arguments are
 * constant (#214). The result is built on the FIRST row call, not in _init:
 * _init's args->lengths are declared maximums, not the actual constant
 * lengths, so converting there could read past a short constant value. */
struct ConstructCache {
    size_t len;          // cached result length (valid only when built)
    bool can_cache;      // all args constant -> safe to build once and reuse
    bool built;          // the cached result is ready
};

bool myvector_construct_init(UDF_INIT* initid, UDF_ARGS* args, char* message) {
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
    size_t alloc_size = sizeof(ConstructCache) + MYVECTOR_CONSTRUCT_MAX_LEN;
    if (myvector_alloc_init_ptr(initid, alloc_size, message))
        return true;

    ConstructCache* hdr = (ConstructCache*)initid->ptr;
    hdr->len = 0;
    hdr->built = false;
    /* A constant arg is non-NULL here; a non-constant one (a column, or per-row
     * options) is NULL, and must be converted every row -- caching it would
     * return the first row's value for all rows (cf. #79). */
    hdr->can_cache = (args->args[0] != nullptr && args->lengths[0] > 0);
    if (args->arg_count >= 2 && args->args[1] == nullptr)
        hdr->can_cache = false;
    return false;
}

char* myvector_construct(UDF_INIT* initid,
                                       UDF_ARGS* args,
                                       char* result,
                                       unsigned long* length,
                                       unsigned char* is_null,
                                       unsigned char* error) {
    ConstructCache* hdr = (ConstructCache*)initid->ptr;
    char* retvec = initid->ptr + sizeof(ConstructCache);

    if (hdr->built) {  // all args constant: built on the first row, reused (#214)
        *length = hdr->len;
        return retvec;
    }

    char* ptr = (char*)args->args[0];
    if (!ptr) {
        *is_null = 1;
        return retvec;
    }
    const char* opt =
        (args->arg_count == 2 && args->args[1]) ? (char*)args->args[1] : nullptr;
    unsigned long optlen =
        (args->arg_count == 2 && args->args[1]) ? args->lengths[1] : 0;

    unsigned long retlen = 0;
    if (!myvector_construct_do_convert(ptr, args->lengths[0], opt, optlen,
                                       retvec, MYVECTOR_CONSTRUCT_MAX_LEN,
                                       &retlen, is_null, error))
        return retvec;

    *length = retlen;
    if (hdr->can_cache && !*error && !*is_null) {  // reuse for the remaining rows
        hdr->len = retlen;
        hdr->built = true;
    }
    return retvec;
}

void myvector_construct_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
}

// UDF: myvector_display
bool myvector_display_init(UDF_INIT* initid, UDF_ARGS* args, char* message) {
    if (args->arg_count == 0 || args->arg_count > 2) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;  // error
    }
    initid->max_length = MYVECTOR_DISPLAY_MAX_LEN;
    if (myvector_alloc_init_ptr(initid, MYVECTOR_DISPLAY_MAX_LEN, message))
        return true;
    if (myvector_component_udf_metadata)
        myvector_component_udf_metadata->result_set(initid, "charset", latin1);
    return false;
}

char* myvector_display(UDF_INIT* initid,
                                     UDF_ARGS* args,
                                     char* result,
                                     unsigned long* length,
                                     unsigned char* is_null,
                                     unsigned char* error) {
    unsigned char* bvec = (unsigned char*)args->args[0];
    FP32* fvec = (FP32*)args->args[0];
    if (!bvec || !args->lengths[0]) {
        *is_null = 1;  // NULL in, NULL out, for this row only (#170)
        return result;
    }
#if MYSQL_VERSION_ID < 90000
    if (args->lengths[0] < static_cast<unsigned long>(MYVECTOR_COLUMN_EXTRA_LEN)) {
        *error = 1;
        *is_null = 1;
        return result;
    }
#endif

    int precision = 0;
    if (args->arg_count > 1 && args->args[1] && args->lengths[1]) {
        precision = atoi((char*)args->args[1]);
    }
    if (!precision)
        precision = MYVECTOR_DISPLAY_DEF_PREC;

    std::stringstream ostr;

#if MYSQL_VERSION_ID < 90000
    ha_checksum cksum1;
    char* raw = (char*)args->args[0];
    memcpy((char*)&cksum1,
           &(raw[args->lengths[0] - sizeof(ha_checksum)]),
           sizeof(ha_checksum));
    ha_checksum cksum2 = my_checksum(
        0, (const unsigned char*)raw, args->lengths[0] - sizeof(ha_checksum));
    if (cksum1 != cksum2) {
        *error = 1;
        *is_null = 1;
        *length = 0;
        return nullptr;  /* Caller treats NULL with *is_null/ *error; no static string lifetime */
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

    result = (char*)initid->ptr;
    size_t out_len = ostr.str().length();
    size_t max_copy = MYVECTOR_DISPLAY_MAX_LEN - 1;
    if (out_len > max_copy)
        out_len = max_copy;
    if (out_len > 0)
        memcpy(result, ostr.str().c_str(), out_len);
    result[out_len] = '\0';
    *length = out_len;

    return result;
}

void myvector_display_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
}

// UDF: myvector_binlog_stop() - stops the binlog listener of online=Y indexes and
// returns the server connection ids of its binlog connections ("16,17"). Their
// server sessions keep a reference to this component's event_tracking_parse
// service, so UNINSTALL COMPONENT fails with ERROR 3540 until they end (#189).
// mysql.MYVECTOR_BINLOG_STOP() calls this and waits for them.
constexpr size_t MYVECTOR_BINLOG_STOP_MAX_LEN = 2048;

bool myvector_binlog_stop_init(UDF_INIT* initid, UDF_ARGS* args, char* message) {
    if (args->arg_count != 0) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;
    }
    // Stopping the listener turns off online updates for every online=Y index, and
    // MySQL has no EXECUTE privilege for UDFs: check the caller here. The procedure
    // that uses it also needs CONNECTION_ADMIN to KILL the listener's sessions.
    if (!myvector_current_user_has_global_grant("CONNECTION_ADMIN")) {
        snprintf(message, MYSQL_ERRMSG_SIZE,
                 "myvector_binlog_stop() requires the CONNECTION_ADMIN privilege");
        return true;
    }
    initid->max_length = MYVECTOR_BINLOG_STOP_MAX_LEN;
    return myvector_alloc_init_ptr(initid, MYVECTOR_BINLOG_STOP_MAX_LEN, message);
}

char* myvector_binlog_stop(UDF_INIT* initid,
                           UDF_ARGS*,
                           char*,
                           unsigned long* length,
                           unsigned char*,
                           unsigned char*) {
    std::string ids = get_binlog_service().stop_and_list_connections();
    size_t n = std::min(ids.size(), MYVECTOR_BINLOG_STOP_MAX_LEN - 1);
    memcpy(initid->ptr, ids.data(), n);
    *length = n;
    return initid->ptr;
}

void myvector_binlog_stop_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
}

// UDF: myvector_index_takeover() - RFC-005 4.10: makes this server the writer of
// every index stored in replicated mode, restarts the binlog listener so that the
// online ones resume from their last checkpoint, and returns a JSON array of
// lines, one per index. mysql.MYVECTOR_INDEX_TAKEOVER() calls this and shows them.
constexpr size_t MYVECTOR_TAKEOVER_MAX_LEN = 1 << 20;

bool myvector_index_takeover_init(UDF_INIT* initid, UDF_ARGS* args, char* message) {
    if (args->arg_count != 0) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true;
    }
    // It changes which server writes every stored index and restarts the
    // listener; MySQL has no EXECUTE privilege for UDFs, so check here. The
    // privilege is the one a promotion needs anyway (STOP REPLICA).
    if (!myvector_current_user_has_global_grant("REPLICATION_SLAVE_ADMIN")) {
        snprintf(message, MYSQL_ERRMSG_SIZE,
                 "myvector_index_takeover() requires the REPLICATION_SLAVE_ADMIN privilege");
        return true;
    }
    initid->max_length = MYVECTOR_TAKEOVER_MAX_LEN;
    initid->ptr = nullptr;
    return false;
}

char* myvector_index_takeover(UDF_INIT* initid,
                              UDF_ARGS*,
                              char*,
                              unsigned long* length,
                              unsigned char*,
                              unsigned char*) {
    std::vector<std::string> lines;
    unsigned long long claimed = 0;
    bool replays_logged = false;
    std::string problem = myvector_takeover_claim(&claimed, &replays_logged);
    if (!problem.empty()) {
        lines.push_back("ERROR: " + problem);
    } else {
        bool copied = false;
        const int state = get_binlog_service().restart_binlog_monitoring(&copied);
        const TakeoverListener listener = state == 0   ? TakeoverListener::kStreaming
                                          : state == 1 ? TakeoverListener::kStarting
                                                       : TakeoverListener::kOff;
        myvector_takeover_report(replays_logged, listener, &lines);
        if (copied)
            lines.push_back("This server was copied from another one: online indexes "
                            "stored in files (storage=file) must be built again here.");
        lines.push_back("This server now writes the index rows (" + std::to_string(claimed) +
                        " taken over). The old primary must be stopped or read-only "
                        "before this server takes writes.");
    }
    std::string out = "[";
    for (size_t i = 0; i < lines.size(); i++) {
        out += i ? ",\"" : "\"";
        for (unsigned char c : lines[i]) {
            if (c == '"' || c == '\\') {
                out += '\\';
                out += (char)c;
            } else if (c < 0x20) {
                out += ' ';
            } else {
                out += (char)c;
            }
        }
        out += '"';
    }
    out += "]";
    if (out.size() >= MYVECTOR_TAKEOVER_MAX_LEN)
        out = "[\"ERROR: the result is too long; see MYVECTOR_INDEX_STATUS for each index\"]";
    free(initid->ptr);
    initid->ptr = static_cast<char*>(malloc(out.size() + 1));
    if (initid->ptr == nullptr) {
        *length = 0;
        return nullptr;
    }
    memcpy(initid->ptr, out.data(), out.size());
    *length = out.size();
    return initid->ptr;
}

void myvector_index_takeover_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
}

// UDF: myvector_distance
bool myvector_distance_init(UDF_INIT* initid,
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

double myvector_distance(UDF_INIT* initid,
                                        UDF_ARGS* args,
                                        unsigned char* is_null,
                                        unsigned char* error) {
    unsigned char* v1_raw = (unsigned char*)args->args[0];
    unsigned long l1 = args->lengths[0];
    unsigned char* v2_raw = (unsigned char*)args->args[1];
    unsigned long l2 = args->lengths[1];

    /* NULL in, NULL out, for this row only. Setting *error here made every
     * later row NULL too (#170). */
    if (!v1_raw || !l1 || !v2_raw || !l2) {
        *is_null = 1;
        return 0.0;
    }

    int dim1 = MyVectorDimFromStorageLength(l1);
    int dim2 = MyVectorDimFromStorageLength(l2);

    /* Different dimensions fail the statement (#171). */
    if (dim1 != dim2 || dim1 == 0) {
        myvector_udf_fail("myvector_distance",
                          "vectors have different dimensions (%d and %d)", dim1, dim2);
        *error = 1;
        return 0.0;
    }

    FP32* v1 = (FP32*)(v1_raw);
    FP32* v2 = (FP32*)(v2_raw);

#if MYSQL_VERSION_ID < 90000
    v1 = (FP32*)(v1_raw);
    v2 = (FP32*)(v2_raw);
#endif

    // Choose distance by optional third argument (default L2)
    MyVectorDistanceFn distfn = computeL2Distance;
    if (initid->ptr) {
        distfn = reinterpret_cast<MyVectorDistanceFn>(initid->ptr);  // constant metric
    } else if (args->arg_count >= 3) {
        if (!args->args[2]) {
            *is_null = 1;  // NULL metric: NULL distance
            return 0.0;
        }
        distfn = myvector_distance_fn(args->args[2], args->lengths[2]);
        if (!distfn) {
            myvector_udf_fail("myvector_distance",
                              "unknown distance metric '%.*s'; use L2, EUCLIDEAN, Cosine or IP",
                              (int)std::min<unsigned long>(args->lengths[2], 64), args->args[2]);
            *error = 1;
            return 0.0;
        }
    }

    double distance = distfn(v1, v2, dim1);
    return distance;
}

void myvector_distance_deinit(UDF_INIT* initid) {
    // No memory to free for myvector_distance
}

// UDF: myvector_construct_binaryvector (deprecated/renamed to myvector_construct with "o=bv")
bool myvector_construct_binaryvector_init(UDF_INIT* initid,
                                                        UDF_ARGS* args,
                                                        char* message) {
    if (args->arg_count != 1) {
        strcpy(message,
               "Incorrect arguments, usage : "
               "myvector_construct_binaryvector(vec_col_expr)");
        return true;  // error
    }
    initid->max_length = MYVECTOR_CONSTRUCT_MAX_LEN;  // Use general construct max len
    return myvector_alloc_init_ptr(initid, initid->max_length, message);
}

char* myvector_construct_binaryvector(UDF_INIT* initid,
                                                    UDF_ARGS* args,
                                                    char* result,
                                                    unsigned long* length,
                                                    unsigned char* is_null,
                                                    unsigned char* error) {
    if (!args->args[0]) {
        *is_null = 1;
        *error = 0;
        return nullptr;
    }
    char* ptr = (char*)args->args[0];
    std::string srctype = "string";  // Default input type for simplicity
    unsigned long arg_len = args->lengths[0];
    return myvector_construct_bv(srctype,
                                 ptr,
                                 (char*)initid->ptr,
                                 arg_len,
                                 initid->max_length,
                                 length,
                                 is_null,
                                 error);
}

void myvector_construct_binaryvector_deinit(UDF_INIT* initid) {
    if (initid && initid->ptr)
        free(initid->ptr);
}

// UDF: myvector_hamming_distance
bool myvector_hamming_distance_init(UDF_INIT* initid,
                                                  UDF_ARGS* args,
                                                  char* message) {
    if (args->arg_count != 2) {
        strcpy(message, ER_MYVECTOR_INCORRECT_ARGUMENTS);
        return true; // error
    }
    return false;
}

double myvector_hamming_distance(UDF_INIT* initid,
                                               UDF_ARGS* args,
                                               unsigned char* is_null,
                                               unsigned char* error) {
    unsigned char* v1_raw = (unsigned char*)args->args[0];
    unsigned long l1 = args->lengths[0];
    unsigned char* v2_raw = (unsigned char*)args->args[1];
    unsigned long l2 = args->lengths[1];

    if (!v1_raw || !l1 || !v2_raw || !l2) {
        *is_null = 1;
        return 0.0;
    }

    int dim1_bits = MyVectorBVDimFromStorageLength(l1);
    int dim2_bits = MyVectorBVDimFromStorageLength(l2);

    if (dim1_bits != dim2_bits || dim1_bits == 0) {
        *is_null = 1;
        return 0.0;
    }

    // HammingDistanceFn expects qty in bits (it divides by sizeof(unsigned long)*8 for loop count)
    size_t qty_bits = static_cast<size_t>(dim1_bits);
    double distance = HammingDistanceFn(v1_raw, v2_raw, (void*)&qty_bits);
    return distance;
}

void myvector_hamming_distance_deinit(UDF_INIT* initid) {
    // No memory to free for myvector_hamming_distance
}


namespace {

/* The UDFs this component registers with the server. */
struct UdfDef {
    const char* name;
    Item_result return_type;
    Udf_func_any func;
    Udf_func_init init;
    Udf_func_deinit deinit;
};

// udf_register(name, return_type, func, init_func, deinit_func); func is cast to Udf_func_any
const UdfDef kUdfs[] = {
    {"myvector_ann_set", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_ann_set),
     myvector_ann_set_init, myvector_ann_set_deinit},
    {"myvector_construct", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_construct),
     myvector_construct_init, myvector_construct_deinit},
    {"myvector_display", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_display),
     myvector_display_init, myvector_display_deinit},
    {"myvector_distance", REAL_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_distance),
     myvector_distance_init, myvector_distance_deinit},
    {"myvector_construct_binaryvector", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_construct_binaryvector),
     myvector_construct_binaryvector_init, myvector_construct_binaryvector_deinit},
    {"myvector_binlog_stop", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_binlog_stop),
     myvector_binlog_stop_init, myvector_binlog_stop_deinit},
    {"myvector_index_takeover", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_index_takeover),
     myvector_index_takeover_init, myvector_index_takeover_deinit},
    {"myvector_hamming_distance", REAL_RESULT,
     reinterpret_cast<Udf_func_any>(myvector_hamming_distance),
     myvector_hamming_distance_init, myvector_hamming_distance_deinit},
};
constexpr size_t kUdfCount = sizeof(kUdfs) / sizeof(kUdfs[0]);

/* Returns 0 on success. */
int register_udf(SERVICE_TYPE(udf_registration)* reg, const UdfDef& d) {
    return reg->udf_register(d.name, d.return_type, d.func, d.init, d.deinit) ? 1 : 0;
}

}  // namespace

class MyVectorUdfServiceImpl : public MyVectorUdfService {
public:
    int register_udfs(SERVICE_TYPE(udf_registration)* udf_registration_service) override {
        int ret = 0;
        for (const UdfDef& d : kUdfs)
            ret |= register_udf(udf_registration_service, d);
        return ret;
    }

    int deregister_udfs(SERVICE_TYPE(udf_registration)* udf_registration_service,
                        bool rollback_on_failure) override {
        int ret = 0;
        bool removed[kUdfCount] = {};

        for (size_t i = 0; i < kUdfCount; i++) {
            int was_present = 0;
            if (udf_registration_service->udf_unregister(kUdfs[i].name, &was_present))
                ret = 1;
            else
                removed[i] = (was_present != 0);
        }

        if (ret && rollback_on_failure) {
            /* MySQL refuses to unregister a UDF a running statement is using. Put back
             * exactly the UDFs this call removed (not the ones that were never removed,
             * whose re-registration would only report a duplicate) so the component
             * that stays loaded is fully functional. */
            for (size_t i = 0; i < kUdfCount; i++) {
                if (removed[i] && register_udf(udf_registration_service, kUdfs[i]))
                    MYVEC_LOG_ERROR(
                        "could not restore UDF %s after a refused unload; "
                        "the component is left without it",
                        kUdfs[i].name);
            }
        }

        return ret;
    }
};

MyVectorUdfServiceImpl s_udf_service_impl;
MyVectorUdfService& s_udf_service = s_udf_service_impl;

SERVICE_REGISTRATION(myvector_udf_service, &s_udf_service_impl);

} // namespace myvector_component
