/* HierarchicalDiskNSW: the graph as rows for InnoDB storage (RFC-005,
 * docs/RFC-005-INNODB-INDEX-STORAGE.md sections 4.2-4.3). Included inside the
 * class, like hnswdisk.i.
 *
 * Each node's level-0 record is [level-0 links | vector | label]. It is split
 * in two so the parts that change at different rates are stored apart:
 *   - vector chunks: (vector | label) for a fixed range of node ids;
 *   - link chunks:   level-0 links for a fixed range of node ids;
 *   - upper rows:    linkLists_[i] (levels 1..L) for each node with L > 0.
 * The header is the same 96 bytes saveIndexHeader() writes to a file.
 *
 * Import is streamed, so a large index is never held twice: beginImport(), then
 * importVectorChunk()/importLinkChunk() for every chunk, endLevel0Import(),
 * importUpper() for every upper row, finishImport(). On any exception the
 * caller deletes the object; every step leaves it in a state clear() can free
 * (cur_element_count stays 0 until the per-node arrays exist).
 *
 * applyStoredDelta() changes a loaded graph into a later checkpoint of the
 * same generation, from the chunks and upper rows that checkpoint replaced. */

    size_t m_importCount{0};  ///< nodes declared by the header being imported
    size_t m_nextVector{0};   ///< next node a vector chunk must start at
    size_t m_nextLink{0};     ///< next node a link chunk must start at

    static constexpr size_t kHeaderBytes =
        6 * sizeof(size_t) + sizeof(int) + sizeof(tableint) + 3 * sizeof(size_t) +
        sizeof(double) + sizeof(size_t);

    template <typename T>
    static void putPOD(std::string &out, const T &v) {
        out.append(reinterpret_cast<const char *>(&v), sizeof(T));
    }
    template <typename T>
    static void getPOD(const std::string &in, size_t &pos, T &v) {
        memcpy(&v, in.data() + pos, sizeof(T));
        pos += sizeof(T);
    }

    /* headerBytes - the header in saveIndexHeader()'s layout. */
    std::string headerBytes() const {
        std::string h;
        size_t cur = cur_element_count;
        putPOD(h, offsetLevel0_);
        putPOD(h, max_elements_);
        putPOD(h, cur);
        putPOD(h, size_data_per_element_);
        putPOD(h, label_offset_);
        putPOD(h, offsetData_);
        putPOD(h, maxlevel_);
        putPOD(h, enterpoint_node_);
        putPOD(h, maxM_);
        putPOD(h, maxM0_);
        putPOD(h, M_);
        putPOD(h, mult_);
        putPOD(h, ef_construction_);
        return h;
    }

    size_t vectorRecordBytes() const { return size_data_per_element_ - size_links_level0_; }
    size_t linkRecordBytes() const { return size_links_level0_; }

    /* exportVectorChunk / exportLinkChunk - the (vector | label) or level-0
     * link records of nodes [first, first + count). */
    std::string exportVectorChunk(size_t first, size_t count) const {
        std::string out;
        out.reserve(count * vectorRecordBytes());
        for (size_t i = first; i < first + count; i++)
            out.append(data_level0_memory_ + i * size_data_per_element_ + offsetData_,
                       vectorRecordBytes());
        return out;
    }
    std::string exportLinkChunk(size_t first, size_t count) const {
        std::string out;
        out.reserve(count * linkRecordBytes());
        for (size_t i = first; i < first + count; i++)
            out.append(data_level0_memory_ + i * size_data_per_element_ + offsetLevel0_,
                       linkRecordBytes());
        return out;
    }

    /* upperLinksBytes - node i's links of levels 1..L, empty if L == 0. */
    std::string upperLinksBytes(size_t i) const {
        if (element_levels_[i] <= 0)
            return std::string();
        return std::string(linkLists_[i], size_links_per_element_ * element_levels_[i]);
    }

    /* beginImport - parse and validate the header (which must declare
     * expected_count nodes, the count stored next to it), allocate the level-0
     * block. */
    void beginImport(SpaceInterface<dist_t> *s, const std::string &header,
                     size_t expected_count, size_t max_elements_i) {
        clear();
        if (header.size() != kHeaderBytes)
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (header size)");
        size_t pos = 0, cur = 0;
        getPOD(header, pos, offsetLevel0_);
        getPOD(header, pos, max_elements_);
        getPOD(header, pos, cur);
        getPOD(header, pos, size_data_per_element_);
        getPOD(header, pos, label_offset_);
        getPOD(header, pos, offsetData_);
        getPOD(header, pos, maxlevel_);
        getPOD(header, pos, enterpoint_node_);
        getPOD(header, pos, maxM_);
        getPOD(header, pos, maxM0_);
        getPOD(header, pos, M_);
        getPOD(header, pos, mult_);
        getPOD(header, pos, ef_construction_);
        if (cur != expected_count)
            throw std::runtime_error(
                "Index seems to be corrupted (header node count differs from the stored count)");
        cur_element_count = cur;  // validateHeader() checks it against capacity
        try {
            validateHeader(s, max_elements_i);
        } catch (...) {
            cur_element_count = 0;  // nothing per-node allocated: keep clear() safe
            throw;
        }
        m_importCount = cur;
        m_nextVector = m_nextLink = 0;
        cur_element_count = 0;  // until endLevel0Import(): see the file comment
        data_level0_memory_ = (char *)malloc(max_elements_ * size_data_per_element_);
        if (data_level0_memory_ == nullptr)
            throw std::runtime_error("Not enough memory: import failed to allocate level0");
    }

    /* importVectorChunk / importLinkChunk - records for nodes [first, ...). */
    void importVectorChunk(size_t first, const std::string &data) {
        importRecords(first, data, vectorRecordBytes(), offsetData_, m_nextVector);
    }
    void importLinkChunk(size_t first, const std::string &data) {
        importRecords(first, data, linkRecordBytes(), offsetLevel0_, m_nextLink);
    }

    /* endLevel0Import - every vector and link chunk is in: register labels and
     * allocate the per-node arrays. */
    void endLevel0Import() {
        /* Every record written exactly once: no gap, no short chunk, so no
         * uninitialized byte of data_level0_memory_ is read as graph data. */
        if (m_nextVector != m_importCount || m_nextLink != m_importCount)
            throw std::runtime_error(
                "Index seems to be corrupted (chunks don't cover every node)");
        cur_element_count = m_importCount;
        try {
            allocateForLoad();
        } catch (...) {
            cur_element_count = 0;  // nothing per-node allocated yet
            throw;
        }
    }

    /* importUpper - node's links of levels 1..L. */
    void importUpper(size_t node, const std::string &links) {
        setUpperLinks(node, links.data(), links.size());
    }

    /* finishImport - checks that need the whole graph. */
    void finishImport() {
        finishLoad();
        validateAdjacency();
    }

    /* validateAdjacency - every neighbor list holds at most maxM0_ (level 0) or
     * maxM_ (upper levels) ids, each naming an existing node that has that
     * level. Searches read as many ids as a list's count says without checking
     * the allocation, so stored data must never get past this with a wrong
     * count (RFC-005 section 4.7). Throws std::runtime_error. */
    void validateAdjacency() const {
        for (tableint i = 0; i < cur_element_count; i++) {
            for (int level = 0; level <= element_levels_[i]; level++) {
                linklistsizeint *ll = get_linklist_at_level(i, level);
                size_t count = getListCount(ll);
                if (count > (level == 0 ? maxM0_ : maxM_))
                    throw std::runtime_error(
                        "Index seems to be corrupted (neighbor count out of range)");
                tableint *ids = (tableint *)(ll + 1);
                for (size_t j = 0; j < count; j++) {
                    if (ids[j] >= cur_element_count)
                        throw std::runtime_error(
                            "Index seems to be corrupted (neighbor id out of range)");
                    if (element_levels_[ids[j]] < level)
                        throw std::runtime_error(
                            "Index seems to be corrupted (neighbor missing that level)");
                }
            }
        }
    }

    /* applyStoredDelta - bring a loaded graph to a later checkpoint of the
     * same generation (RFC-005 4.10, a follower): `header` and `expected_count`
     * are that checkpoint's; vectors and links hold whole chunks, by first
     * node, and upper a node's links of levels 1..L, for everything that
     * changed since the checkpoint the graph is at. The caller holds the
     * graph exclusively.
     *
     * base_count is the node count of the checkpoint the graph is at. A
     * follower that applies row changes of its own on top of a checkpoint
     * (catch-up, Phase 2c) has more nodes than that: they are dropped here,
     * and the caller has put into vectors, links and upper the stored chunks
     * and rows of every earlier node it changed, so that the graph is the
     * writer's again.
     *
     * Throws std::runtime_error (or bad_alloc). *changed says whether the
     * graph was touched by then: if not, it is still the earlier checkpoint;
     * if so, it is neither and must be replaced. Everything that can be
     * checked is checked before the first byte is copied. */
    typedef std::vector<std::pair<size_t, std::string>> StoredRows;
    void applyStoredDelta(const std::string &header, size_t expected_count,
                          const StoredRows &vectors, const StoredRows &links,
                          const StoredRows &upper, size_t base_count, bool *changed) {
        *changed = false;
        if (header.size() != kHeaderBytes)
            throw std::runtime_error("checkpoint header has the wrong size");
        size_t pos = 0, h_offsetLevel0 = 0, h_max = 0, cur = 0, h_size = 0, h_label = 0,
               h_offsetData = 0, h_maxM = 0, h_maxM0 = 0, h_M = 0, h_efc = 0;
        int h_maxlevel = 0;
        tableint h_enter = 0;
        double h_mult = 0;
        getPOD(header, pos, h_offsetLevel0);
        getPOD(header, pos, h_max);
        getPOD(header, pos, cur);
        getPOD(header, pos, h_size);
        getPOD(header, pos, h_label);
        getPOD(header, pos, h_offsetData);
        getPOD(header, pos, h_maxlevel);
        getPOD(header, pos, h_enter);
        getPOD(header, pos, h_maxM);
        getPOD(header, pos, h_maxM0);
        getPOD(header, pos, h_M);
        getPOD(header, pos, h_mult);
        getPOD(header, pos, h_efc);
        const size_t local = cur_element_count;  // with the nodes added here since
        if (base_count > local)
            throw std::runtime_error("graph has fewer nodes than its checkpoint");
        const size_t old = base_count;
        /* A generation's shape never changes, and it only gains nodes. */
        if (h_size != size_data_per_element_ || h_maxM != maxM_ || h_maxM0 != maxM0_ ||
            h_M != M_ || h_mult != mult_)
            throw std::runtime_error("checkpoint header describes another graph");
        if (cur != expected_count || cur < old ||
            cur > std::numeric_limits<tableint>::max())
            throw std::runtime_error("checkpoint header has an impossible node count");
        bool empty_sentinel = cur == 0 && h_maxlevel == -1;
        if ((h_maxlevel < 0 && !empty_sentinel) || h_maxlevel > kMaxSaneLevel ||
            (cur > 0 && h_enter >= cur))
            throw std::runtime_error("checkpoint header has an impossible entry point");

        /* Whole records inside the node count, in ascending order; every new
         * node must come with its vector and its level-0 links. */
        auto checkRecords = [&](const StoredRows &rows, size_t record, const char *what) {
            size_t covered = old, last_end = 0;
            for (const auto &r : rows) {
                size_t first = r.first, bytes = r.second.size();
                if (record == 0 || bytes == 0 || bytes % record != 0)
                    throw std::runtime_error(std::string("checkpoint ") + what +
                                             " chunk is not a whole number of records");
                size_t count = bytes / record;
                if (first < last_end || first > cur || count > cur - first)
                    throw std::runtime_error(std::string("checkpoint ") + what +
                                             " chunk is out of place");
                last_end = first + count;
                if (first <= covered && last_end > covered)
                    covered = last_end;
            }
            if (covered < cur)
                throw std::runtime_error(std::string("checkpoint lacks the ") + what +
                                         " records of new nodes");
        };
        checkRecords(vectors, vectorRecordBytes(), "vector");
        checkRecords(links, linkRecordBytes(), "link");
        for (const auto &r : upper) {
            size_t node = r.first, len = r.second.size();
            if (node >= cur || len == 0 || len % size_links_per_element_ != 0 ||
                len / size_links_per_element_ > (size_t)kMaxSaneLevel)
                throw std::runtime_error("checkpoint upper-level links are out of place");
            /* A node keeps its level for life (a replaced deleted node too). */
            if (node < old && element_levels_[node] != (int)(len / size_links_per_element_))
                throw std::runtime_error("checkpoint changes a node's level");
        }

        if (cur > max_elements_)
            resizeIndex(std::max(h_max, cur));  // leaves the graph as it was if it throws
        *changed = true;
        /* Nodes this server added are not the checkpoint's: free their upper
         * levels. The checkpoint's own new nodes take the same ids. */
        for (size_t i = old; i < local; i++)
            if (element_levels_[i] > 0)
                free(linkLists_[i]);
        for (size_t i = old; i < std::max(cur, local); i++) {
            element_levels_[i] = 0;
            linkLists_[i] = nullptr;
        }
        auto copyRecords = [&](const StoredRows &rows, size_t record, size_t offset) {
            for (const auto &r : rows) {
                size_t count = r.second.size() / record;
                for (size_t k = 0; k < count; k++)
                    memcpy(data_level0_memory_ + (r.first + k) * size_data_per_element_ + offset,
                           r.second.data() + k * record, record);
            }
        };
        copyRecords(vectors, vectorRecordBytes(), offsetData_);
        copyRecords(links, linkRecordBytes(), offsetLevel0_);
        cur_element_count = cur;
        for (const auto &r : upper) {
            if (element_levels_[r.first] == 0)
                linkLists_[r.first] = nullptr;  // never allocated: nothing to free
            setUpperLinks(r.first, r.second.data(), r.second.size());
        }
        maxlevel_ = h_maxlevel;
        enterpoint_node_ = h_enter;
        /* Everything derived from the records, as a load computes it. */
        {
            std::unique_lock<std::mutex> lock(label_lookup_lock);
            label_lookup_.clear();
            for (size_t i = 0; i < cur; i++)
                label_lookup_[getExternalLabel(i)] = i;
        }
        num_deleted_ = 0;
        {
            std::unique_lock<std::mutex> lock(deleted_elements_lock);
            deleted_elements.clear();
        }
        finishLoad();
        validateAdjacency();
    }

private:
    void importRecords(size_t first, const std::string &data, size_t record,
                       size_t offset, size_t &next) {
        if (record == 0 || data.empty() || data.size() % record != 0)
            throw std::runtime_error(
                "Index seems to be corrupted (chunk size not a whole number of records)");
        size_t count = data.size() / record;
        if (first != next)
            throw std::runtime_error(
                "Index seems to be corrupted (chunk doesn't start where the last ended)");
        if (first > m_importCount || count > m_importCount - first)
            throw std::runtime_error(
                "Index seems to be corrupted (chunk past the node count)");
        next = first + count;
        for (size_t k = 0; k < count; k++)
            memcpy(data_level0_memory_ + (first + k) * size_data_per_element_ + offset,
                   data.data() + k * record, record);
    }

public:
