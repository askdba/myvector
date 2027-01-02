// Standalone unit test for MyVectorOptions (include/myvectorutils.h).
//
// Build and run from the repository root:
//   g++ -std=c++17 -I include tests/test_myvector_options.cc -o /tmp/test_myvector_options && /tmp/test_myvector_options
//
// Background: index options are read from the column COMMENT. The documented form has a
// '|' start marker ("MYVECTOR Column |type=HNSW,..."), but the smoke, benchmark and
// pre-release scripts write "MYVECTOR COLUMN type=hnsw,..." with no marker. Without
// handling for that prefix the first key parsed as "MYVECTOR COLUMN type", the index
// type came back empty and the index silently fell back to KNN.

#include <cstdio>
#include <string>

#include "myvectorutils.h"

static int failures = 0;

#define CHECK_EQ(actual, expected, what)                                            \
    do {                                                                            \
        std::string a_ = (actual);                                                  \
        std::string e_ = (expected);                                                \
        if (a_ != e_) {                                                             \
            std::printf("FAIL: %s: expected '%s', got '%s'\n", what, e_.c_str(),    \
                        a_.c_str());                                                \
            failures++;                                                             \
        } else {                                                                    \
            std::printf("PASS: %s\n", what);                                        \
        }                                                                           \
    } while (0)

#define CHECK_TRUE(cond, what)                                                      \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::printf("FAIL: %s\n", what);                                        \
            failures++;                                                             \
        } else {                                                                    \
            std::printf("PASS: %s\n", what);                                        \
        }                                                                           \
    } while (0)

int main() {
    {
        // Form used by the scripts: prefix, no '|' marker.
        MyVectorOptions o("MYVECTOR COLUMN type=hnsw,dim=3,size=1000,m=16,ef=50,idcol=id,dist=L2");
        CHECK_TRUE(o.isValid(), "no-pipe prefix: valid");
        CHECK_EQ(o.getOption("type"), "hnsw", "no-pipe prefix: type");
        CHECK_EQ(o.getOption("dim"), "3", "no-pipe prefix: dim");
        CHECK_EQ(o.getOption("idcol"), "id", "no-pipe prefix: idcol");
        CHECK_EQ(o.getOption("dist"), "L2", "no-pipe prefix: dist");
    }
    {
        // The prefix is matched case-insensitively (the stored procedures use LOCATE,
        // which is case-insensitive) and tolerates extra spaces.
        MyVectorOptions o("myvector column   type=HNSW,dim=50");
        CHECK_TRUE(o.isValid(), "lower-case prefix: valid");
        CHECK_EQ(o.getOption("type"), "HNSW", "lower-case prefix: type");
        CHECK_EQ(o.getOption("dim"), "50", "lower-case prefix: dim");
    }
    {
        // Documented form with the '|' start marker must keep working.
        MyVectorOptions o("MYVECTOR Column |type=HNSW,dim=50,size=400000,dist=L2,m=64,ef=100");
        CHECK_TRUE(o.isValid(), "pipe marker: valid");
        CHECK_EQ(o.getOption("type"), "HNSW", "pipe marker: type");
        CHECK_EQ(o.getOption("m"), "64", "pipe marker: m");
    }
    {
        // Bare option list (used for search options such as "nn=10,ef_search=64").
        MyVectorOptions o("nn=10,ef_search=64");
        CHECK_TRUE(o.isValid(), "bare list: valid");
        CHECK_EQ(o.getOption("nn"), "10", "bare list: nn");
    }
    {
        // A key that merely starts like the prefix must not be eaten.
        MyVectorOptions o("MYVECTORX=1,type=KNN");
        CHECK_EQ(o.getOption("type"), "KNN", "similar-looking key: type");
    }
    {
        // #158: a line break, tab or CRLF after the prefix (a multi-line COMMENT) must
        // parse the same as a space. It used to leave the prefix in the first key, so
        // the type read as empty and the index silently fell back to KNN.
        const char* forms[][2] = {
            {"MYVECTOR COLUMN\n    type=hnsw,dim=16,idcol=id,dist=L2", "newline after prefix"},
            {"MYVECTOR COLUMN\ttype=hnsw,dim=16,idcol=id,dist=L2", "tab after prefix"},
            {"MYVECTOR COLUMN\r\ntype=hnsw,dim=16,idcol=id,dist=L2", "CRLF after prefix"},
            {"\n  MYVECTOR COLUMN type=hnsw,dim=16,idcol=id,dist=L2", "leading newline"},
            {"\t MYVECTOR COLUMN\n type=hnsw,\n dim=16,\n idcol=id,\n dist=L2\n",
             "whitespace around every option"},
        };
        for (auto& f : forms) {
            MyVectorOptions o(f[0]);
            std::string what = f[1];
            CHECK_TRUE(o.isValid(), (what + ": valid").c_str());
            CHECK_EQ(o.getOption("type"), "hnsw", (what + ": type").c_str());
            CHECK_EQ(o.getOption("dim"), "16", (what + ": dim").c_str());
            CHECK_EQ(o.getOption("dist"), "L2", (what + ": dist").c_str());
        }
    }
    {
        // Pipe marker with a line break after it.
        MyVectorOptions o("MYVECTOR Column |\n  type=HNSW_BV,dim=64");
        CHECK_EQ(o.getOption("type"), "HNSW_BV", "pipe marker + newline: type");
    }
    {
        // The prefix must be followed by whitespace: a longer key is not truncated.
        MyVectorOptions o("MYVECTOR COLUMNX=1,type=KNN");
        CHECK_EQ(o.getOption("MYVECTOR COLUMNX"), "1", "MYVECTOR COLUMNX key kept whole");
        CHECK_EQ(o.getOption("type"), "KNN", "MYVECTOR COLUMNX: type");
    }
    {
        // lrtrim trims all whitespace at both ends and still collapses inner space runs.
        CHECK_EQ(lrtrim(" \t\r\n a  b \n\t"), "a b", "lrtrim: all whitespace");
        CHECK_EQ(lrtrim("abc"), "abc", "lrtrim: nothing to trim");
        CHECK_EQ(lrtrim(" \n\t "), "", "lrtrim: whitespace only");
        std::vector<std::string> parts;
        split("test.t1,\n 'id',\n\ttest.t1.v", parts);
        CHECK_TRUE(parts.size() == 3, "split: 3 parts");
        CHECK_EQ(parts[1], "'id'", "split: newline before element trimmed");
        CHECK_EQ(parts[2], "test.t1.v", "split: tab before element trimmed");
    }
    {
        // Malformed input is still rejected.
        MyVectorOptions o("MYVECTOR COLUMN type");
        CHECK_TRUE(!o.isValid(), "prefix then key without '=': invalid");
    }

    {
        // Index file base path. An empty index dir (the component default: nothing sets
        // myvector_index_dir) used to give "/<name>", the filesystem root, which mysqld
        // cannot write; it must be relative to the server's working directory (datadir).
        CHECK_EQ(MyVectorIndexBase("", "db.t.vec"), "./db.t.vec", "empty index dir -> relative");
        CHECK_EQ(MyVectorIndexBase("/var/lib/mysql", "db.t.vec"), "/var/lib/mysql/db.t.vec",
                 "index dir without trailing slash");
        CHECK_EQ(MyVectorIndexBase("/var/lib/mysql/", "db.t.vec"), "/var/lib/mysql/db.t.vec",
                 "index dir with trailing slash");
    }

    {
        // getIntOption: a value that does not fit an int is invalid, not its
        // low 32 bits (4294975488 = 2^32 + 8192 used to come back as 8192).
        MyVectorOptions o("a=8192,b=4294975488,c=-4294975488,d=12x,e=2147483647");
        bool ok = false;
        CHECK_TRUE(o.getIntOption("a", 7, &ok) == 8192 && ok, "getIntOption: plain value");
        CHECK_TRUE(o.getIntOption("b", 7, &ok) == 7 && !ok, "getIntOption: above INT_MAX is invalid");
        CHECK_TRUE(o.getIntOption("c", 7, &ok) == 7 && !ok, "getIntOption: below INT_MIN is invalid");
        CHECK_TRUE(o.getIntOption("d", 7, &ok) == 7 && !ok, "getIntOption: trailing text is invalid");
        CHECK_TRUE(o.getIntOption("e", 7, &ok) == 2147483647 && ok, "getIntOption: INT_MAX");
        CHECK_TRUE(o.getIntOption("zz", 7, &ok) == 7 && ok, "getIntOption: missing uses the default");
    }

    {
        // parseConfigFileText: myvector.cnf, one option per line (#379). The
        // component used to join the lines with commas and parse them as
        // column options: an empty value ended the parsing, a '|' dropped
        // everything before it and a ',' split the value.
        auto get = [](const std::string& text, const char* key) {
            std::string found = "<missing>";
            for (auto& kv : parseConfigFileText(text))
                if (kv.first == key)
                    found = kv.second;  // the last one wins
            return found;
        };
        const std::string f =
            "# a comment, with = in it\n"
            "\n"
            "myvector_socket=\n"
            "  myvector_host = 127.0.0.1\t\n"
            "not an option\n"
            "myvector_user_id=first\n"
            "myvector_user_id=app\n"
            "myvector_user_password=a|b,c=d #e  f\n"
            "=no key\n"
            "unknown_key=x\n"
            "myvector_port=3306";
        CHECK_EQ(get(f, "myvector_socket"), "", "cnf: an empty value is an option");
        CHECK_EQ(get(f, "myvector_host"), "127.0.0.1",
                 "cnf: options after an empty value; spaces and tabs around key and value");
        CHECK_EQ(get(f, "myvector_user_id"), "app", "cnf: a key given twice keeps the last value");
        CHECK_EQ(get(f, "myvector_user_password"), "a|b,c=d #e  f",
                 "cnf: '|', ',', '=', '#' and inner spaces stay in a value");
        CHECK_EQ(get(f, "myvector_port"), "3306", "cnf: last line without a line end");
        CHECK_EQ(get(f, "unknown_key"), "x", "cnf: an unknown key is returned (and ignored by the reader)");
        CHECK_TRUE(parseConfigFileText(f).size() == 7,
                   "cnf: comment, empty line, line without '=' and empty key are skipped");
        CHECK_EQ(get("myvector_user_password=p|q\r\nmyvector_host=h\r\n", "myvector_user_password"),
                 "p|q", "cnf: the CR of a CRLF line end is dropped");
        CHECK_EQ(get("myvector_host=h\r\nmyvector_socket=\r\n", "myvector_socket"), "",
                 "cnf: CRLF after an empty value");
        CHECK_EQ(get(" # indented=comment\n", "# indented"), "comment",
                 "cnf: only a '#' in the first column starts a comment (as on the plugin)");
        CHECK_TRUE(parseConfigFileText("").empty(), "cnf: an empty file has no options");
    }

    {
        // dist= per index type (#381): the MYVECTOR(...) DDL accepts only a metric
        // the index type acts on. dist=IP on HNSW used to pass and build L2.
        CHECK_EQ(MyVectorDistValuesText("KNN"), "L2, Euclidean, Cosine or IP", "dist list: KNN");
        CHECK_EQ(MyVectorDistValuesText("HNSW"), "L2, Euclidean, Cosine, CosineNorm or Angular",
                 "dist list: HNSW");
        CHECK_EQ(MyVectorDistValuesText("HNSW_BV"), "Hamming", "dist list: HNSW_BV");
        CHECK_EQ(MyVectorDistValuesText("IVF"), "", "dist list: unknown type");
        CHECK_TRUE(MyVectorDistSupported("KNN", "IP") && MyVectorDistSupported("KNN", "ip") &&
                       MyVectorDistSupported("KNN", "l2") && MyVectorDistSupported("KNN", "COSINE") &&
                       MyVectorDistSupported("KNN", "euclidean"),
                   "dist: KNN accepts L2, Euclidean, Cosine, IP in any case");
        CHECK_TRUE(!MyVectorDistSupported("KNN", "CosineNorm") &&
                       !MyVectorDistSupported("KNN", "Angular") &&
                       !MyVectorDistSupported("KNN", "Hamming"),
                   "dist: KNN refuses CosineNorm, Angular, Hamming");
        CHECK_TRUE(MyVectorDistSupported("HNSW", "L2") && MyVectorDistSupported("HNSW", "Euclidean") &&
                       MyVectorDistSupported("HNSW", "cosine") &&
                       MyVectorDistSupported("HNSW", "cosinenorm") &&
                       MyVectorDistSupported("HNSW", "ANGULAR"),
                   "dist: HNSW accepts L2, Euclidean, Cosine, CosineNorm, Angular in any case");
        CHECK_TRUE(!MyVectorDistSupported("HNSW", "IP") && !MyVectorDistSupported("HNSW", "ip") &&
                       !MyVectorDistSupported("HNSW", "Hamming"),
                   "dist: HNSW refuses IP and Hamming");
        CHECK_TRUE(MyVectorDistSupported("HNSW_BV", "Hamming") &&
                       MyVectorDistSupported("HNSW_BV", "hamming"),
                   "dist: HNSW_BV accepts Hamming in any case");
        CHECK_TRUE(!MyVectorDistSupported("HNSW_BV", "L2") && !MyVectorDistSupported("HNSW_BV", "Cosine") &&
                       !MyVectorDistSupported("HNSW_BV", "IP"),
                   "dist: HNSW_BV refuses L2, Cosine, IP");
        CHECK_TRUE(!MyVectorDistSupported("HNSW", "") && !MyVectorDistSupported("HNSW", "L") &&
                       !MyVectorDistSupported("HNSW", "L22") && !MyVectorDistSupported("IVF", "L2"),
                   "dist: empty, prefix, longer value and unknown type are refused");
    }

    {
        // The column type the MYVECTOR(...) DDL declares (#397). A bit-vector column
        // (HNSW_BV) is VARBINARY also where the server has VECTOR (MySQL 9.0 and later):
        // a VECTOR(dim) column holds dim floats and refuses dim/8 bytes of bits.
        CHECK_EQ(MyVectorColumnSqlType("HNSW", 768, 3072, true), "VECTOR(768)",
                 "column type: HNSW with VECTOR");
        CHECK_EQ(MyVectorColumnSqlType("KNN", 4, 16, true), "VECTOR(4)",
                 "column type: KNN with VECTOR");
        CHECK_EQ(MyVectorColumnSqlType("HNSW_BV", 64, 8, true), "VARBINARY(8)",
                 "column type: HNSW_BV with VECTOR is VARBINARY");
        CHECK_EQ(MyVectorColumnSqlType("HNSW", 768, 3080, false), "VARBINARY(3080)",
                 "column type: HNSW without VECTOR");
        CHECK_EQ(MyVectorColumnSqlType("HNSW_BV", 64, 16, false), "VARBINARY(16)",
                 "column type: HNSW_BV without VECTOR");
    }

    if (failures) {
        std::printf("\n%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("\nall checks passed\n");
    return 0;
}
