#pragma once
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

/* A generic key-value map for options */
typedef std::unordered_map<std::string, std::string> OptionsMap;

/* Trim leading & trailing whitespace (spaces, tabs, CR, LF), and collapse
 * runs of inner spaces to one */
inline std::string lrtrim(const std::string& str) {
    static const std::regex re("^\\s+|\\s+$|( ) +");
    std::string ret = std::regex_replace(str, re, "$1");

    return ret;
}

/* Split a string at comma and return ordered list */
inline void split(const std::string& str, std::vector<std::string>& out) {
    static const std::regex re("[^,]+");

    std::sregex_iterator current(str.begin(), str.end(), re);
    std::sregex_iterator end;
    while (current != end) {
        std::string val = lrtrim((*current).str());
        out.push_back(val);
        current++;
    }
}

/* parseConfigFileText - the options of a config file (myvector.cnf), in the
 * order of the file. The rules are those of the plugin's reader
 * (parseConfigOptionsFromText in src/myvector_binlog.cc), which the component
 * shares through this function:
 *   - one option per line, "key = value", split at the first '=': the value
 *     may hold any character, '=', ',', '|' and '#' included;
 *   - spaces and tabs around the key and around the value are dropped, the
 *     ones inside a value are kept;
 *   - an empty value ("myvector_socket=") is an option with an empty value;
 *   - a line that starts with '#', a line without '=' (an empty line too) and
 *     a line with an empty key are skipped;
 *   - a key given twice keeps its last value (the caller's map does that);
 *     keys nobody asks for are ignored.
 * One difference from the plugin: the '\r' of a CRLF line end is dropped, as
 * the component has always done; the plugin keeps it in the value. */
inline std::vector<std::pair<std::string, std::string>> parseConfigFileText(
    const std::string& content) {
    std::vector<std::pair<std::string, std::string>> out;
    auto trim = [](std::string& t) {
        size_t b = t.find_first_not_of(" \t");
        if (b == std::string::npos) {
            t.clear();
            return;
        }
        t = t.substr(b, t.find_last_not_of(" \t") - b + 1);
    };
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos)
            nl = content.size();
        std::string line = content.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        trim(k);
        trim(v);
        if (!k.empty())
            out.emplace_back(k, v);
    }
    return out;
}

/* Base path (without extension) of an index's on-disk files: <dir>/<name>.
 * An empty dir means "not configured" (the component has no way to set
 * myvector_index_dir), and is taken relative to the server's working directory,
 * which is its datadir, the same way binlog_state.json is located. Joining an
 * empty dir naively gives "/<name>" in the filesystem root, which mysqld cannot
 * write to. */
inline std::string MyVectorIndexBase(const std::string& dir,
                                     const std::string& name) {
    std::string base = dir.empty() ? std::string(".") : dir;
    if (base.back() != '/')
        base.push_back('/');
    // `name` is the index id (db.table.column), derived from a caller-chosen
    // column name/comment and not otherwise restricted to a safe character
    // set. Neutralize path separators so it can never escape `dir` (e.g. via
    // a column named ".." or containing "/"), regardless of how the caller
    // obtained it.
    std::string safe_name;
    safe_name.reserve(name.size());
    for (char c : name)
        safe_name += (c == '/' || c == '\\' || c == '\0') ? '_' : c;
    return base + safe_name;
}

/* Helper class to manage vector index options as k-v map.
 * e.g type=HNSW,dim=1536,size=1000000,M=64,ef=100
 */
class MyVectorOptions {
private:
    /* Skip a leading "MYVECTOR COLUMN" (any case) that has no '|' start marker, so
     * that "MYVECTOR COLUMN type=hnsw,dim=3" parses like "type=hnsw,dim=3". Without
     * this the first key becomes "MYVECTOR COLUMN type", the type reads as empty and
     * the index silently falls back to KNN. Leading whitespace is skipped, and the
     * prefix must be followed by whitespace (a space, tab or line break, as in a
     * multi-line COMMENT, #158) so a longer key is never truncated. Returns line
     * unchanged if it does not match. */
    static const char* skipColumnPrefix(const char* line) {
        static const char prefix[] = "MYVECTOR COLUMN";
        const size_t n = sizeof(prefix) - 1;
        const char* p = line;
        while (std::isspace(static_cast<unsigned char>(*p)))
            p++;
        for (size_t i = 0; i < n; i++) {
            if (!p[i] || std::toupper(static_cast<unsigned char>(p[i])) != prefix[i])
                return line;
        }
        return std::isspace(static_cast<unsigned char>(p[n])) ? p + n : line;
    }

    /* Returns true on success, false on format error */
    bool parseKV(const char* line) {
        /* e.g options list-MYVECTOR(type=hnsw,dim=50,size=4000000,M=64,ef=100)
         */
        const char* ptr1 = line;
        if (std::strchr(line, '|'))  /// start marker
        {
            ptr1 = std::strchr(line, '|');
            ptr1++;
        } else {
            ptr1 = skipColumnPrefix(line);
        }
        std::string sline(ptr1);
        std::vector<std::string> listoptions;

        split(sline, listoptions);

        for (auto s : listoptions) {
            size_t eq = s.find_first_of('=');
            if (eq == std::string::npos)  /// badly formed
                return false;

            std::string k = s.substr(0, eq);
            std::string v = s.substr(eq + 1);

            k = lrtrim(k);
            v = lrtrim(v);

            if (!k.length() || !v.length())
                return false;

            setOption(k, v);
        }

        return true;
    } /* parseKV */

public:
    MyVectorOptions(const std::string& options) {
        m_valid = false;
        if (parseKV(options.c_str()))
            m_valid = true;
    }

    bool isValid() const { return m_valid; }

    void setOption(const std::string& name, const std::string& val) {
        m_options[name] = val;
    }

    std::string getOption(const std::string& name) {
        std::string ret = "";
        if (m_options.find(name) != m_options.end())
            ret = m_options[name];
        return ret;
    }

    /* getIntOption - Safely parse an integer option with validation.
     * Returns the parsed value, or defaultVal if the option is missing or
     * invalid. Sets valid to false if the value exists but is not a valid
     * integer.
     */
    int getIntOption(const std::string& name,
                     int defaultVal = 0,
                     bool* valid = nullptr) {
        std::string val = getOption(name);
        if (val.empty()) {
            if (valid)
                *valid = true;  // Missing is OK, use default
            return defaultVal;
        }

        char* end = nullptr;
        errno = 0;
        long result = strtol(val.c_str(), &end, 10);

        // Check if entire string was consumed (valid integer)
        if (end == val.c_str() || *end != '\0') {
            if (valid)
                *valid = false;
            return defaultVal;
        }

        /* A value that doesn't fit an int is invalid, not its low 32 bits:
         * 4294975488 must not come back as 8192. */
        if (errno == ERANGE || result < INT_MIN || result > INT_MAX) {
            if (valid)
                *valid = false;
            return defaultVal;
        }

        if (valid)
            *valid = true;
        return static_cast<int>(result);
    }

    /* Whether two option lists say the same apart from one key. */
    bool sameExcept(const MyVectorOptions& other, const std::string& key) const {
        OptionsMap a = m_options, b = other.m_options;
        a.erase(key);
        b.erase(key);
        return a == b;
    }

private:
    OptionsMap m_options;
    bool m_valid;
};

/* Backtick-quote a database/table/column identifier for safe interpolation
 * into SQL text, doubling any embedded backtick. Defined in
 * myvectorutils.cc. */
std::string quote_identifier(const std::string& identifier);

/* The dist= values each index type accepts, as the MYVECTOR(...) DDL checks
 * them (#381). They are the values the index implementations act on:
 *   KNN     (KNNIndex)         L2, Euclidean (= L2), Cosine, IP
 *   HNSW    (HNSWMemoryIndex)  L2, Euclidean (= L2), Cosine, CosineNorm, Angular
 *   HNSW_BV (HNSWMemoryIndex)  Hamming: a bit-vector index has no other metric
 * A value outside its type's list is not an error when an index is opened
 * from an existing column comment: it is logged and L2 is used (HNSW_BV:
 * Hamming, always), so a column created before the DDL check keeps working.
 *
 * MyVectorDistValuesForType() returns the list for an upper-case type name,
 * nullptr for an unknown type. The list ends with a nullptr. */
inline const char* const* MyVectorDistValuesForType(const std::string& typeUpper) {
    static const char* const knn[] = {"L2", "Euclidean", "Cosine", "IP", nullptr};
    static const char* const hnsw[] = {"L2", "Euclidean", "Cosine", "CosineNorm",
                                       "Angular", nullptr};
    static const char* const hnswbv[] = {"Hamming", nullptr};
    if (typeUpper == "KNN")
        return knn;
    if (typeUpper == "HNSW")
        return hnsw;
    if (typeUpper == "HNSW_BV")
        return hnswbv;
    return nullptr;
}

/* "L2, Euclidean, Cosine or IP" - for error messages. "" for an unknown type. */
inline std::string MyVectorDistValuesText(const std::string& typeUpper) {
    const char* const* values = MyVectorDistValuesForType(typeUpper);
    std::string text;
    for (size_t i = 0; values && values[i]; i++) {
        if (i)
            text += values[i + 1] ? ", " : " or ";
        text += values[i];
    }
    return text;
}

/* True if the index type (upper case) accepts this dist value, in any case. */
inline bool MyVectorDistSupported(const std::string& typeUpper,
                                  const std::string& dist) {
    const char* const* values = MyVectorDistValuesForType(typeUpper);
    for (size_t i = 0; values && values[i]; i++) {
        const std::string v(values[i]);
        if (v.size() != dist.size())
            continue;
        bool same = true;
        for (size_t j = 0; same && j < v.size(); j++)
            same = (std::toupper(static_cast<unsigned char>(v[j])) ==
                    std::toupper(static_cast<unsigned char>(dist[j])));
        if (same)
            return true;
    }
    return false;
}

/* The SQL type the MYVECTOR(...) DDL rewrite gives a column (#397).
 *   typeUpper     the index type, upper case
 *   dim           the dim= option
 *   storageBytes  bytes of one stored value in a VARBINARY column
 *                 (MyVectorStorageLength() / MyVectorBVStorageLength())
 *   nativeVector  the server has the VECTOR type (MySQL 9.0 and later)
 * A float vector is VECTOR(dim) where the server has that type and VARBINARY
 * elsewhere. A bit vector (HNSW_BV) is dim/8 bytes, not dim floats: a VECTOR
 * column takes only the ones whose bytes read as floats and refuses the rest
 * (ERROR 6136), so its column is VARBINARY on every version. */
inline std::string MyVectorColumnSqlType(const std::string& typeUpper,
                                         int dim,
                                         size_t storageBytes,
                                         bool nativeVector) {
    if (nativeVector && typeUpper != "HNSW_BV")
        return "VECTOR(" + std::to_string(dim) + ")";
    return "VARBINARY(" + std::to_string(storageBytes) + ")";
}

/* Escape a value for safe interpolation into a single-quoted SQL string
 * literal (default SQL mode: backslash escapes enabled). Equivalent to
 * mysql_real_escape_string()'s default behavior, reimplemented locally
 * because that symbol is not reliably available to a loaded plugin (only a
 * subset of libmysqlclient is exported by mysqld to plugins, and it does not
 * include this one on every build). Defined in myvectorutils.cc. */
std::string escape_sql_string_literal(const std::string& value);

#ifdef TODO
/* Compare 2 binlog coordinates */
int binlogPositionCompare(const std::string& file1,
                          size_t pos1,
                          const std::string& file2,
                          size_t pos2) {
    if ((file2 == file1 && pos2 > pos1) || (file2 > file1))
        return 1;
    else if (file2 == file1 && pos2 == pos1)
        return 0;
    else
        return -1;
}
#endif