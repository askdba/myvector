/* hnswdisk.i - This file is included in hnswdisk.h inside the 
 * class HierarchicalDiskNSW. All the following code is thus part of
 * class HierarchicalDiskNSW. The code in this file implements HNSW
 * incremental disk persistence and crash recovery for MyVector.
 */

/* Flush list is partitioned/sharded to avoid mutex contention during
 * high volume, parallel insert.
 */
#define FLUSH_LIST_PARTS                             32
    
    void Write(int fd, void * buf, size_t nbytes,
               const std::string & file, int line)
    {
        ssize_t rc = write(fd, buf, nbytes);
        if (rc < 0 || static_cast<size_t>(rc) != nbytes)
        {
            std::stringstream ss;
            ss << "Error writing " << nbytes << " bytes to " << file
               << " at line " << line << ",rc = " << rc << ",errno = " << errno;
            throw std::runtime_error(ss.str());
        }
    }

    void Read(int fd, void * buf, size_t nbytes,
              const std::string & file, int line)
    {
        ssize_t rc = read(fd, buf, nbytes);
        if (rc < 0 || static_cast<size_t>(rc) != nbytes)
        {
            std::stringstream ss;
            ss << "Error reading " << nbytes << " bytes from " << file
               << " at line " << line << ",rc = " << rc << ",errno = " << errno;
            throw std::runtime_error(ss.str());
        }
    }

    void Fsync(int fd, const std::string & file)
    {
        int rc = fsync(fd);
        if (rc != 0)
        {
            std::stringstream ss;
            ss << "Error during fsync() on " <<  file 
               << ",fd = " << fd << ",rc = " << rc << ",errno = " << errno;
            throw std::runtime_error(ss.str());
        }
    }

    void Close(int fd, const std::string & file)
    {
        int rc = close(fd);
        if (rc != 0)
        {
            std::stringstream ss;
            ss << "Error during close() on " <<  file 
               << ",fd = " << fd << ",rc = " << rc << ",errno = " << errno;
            throw std::runtime_error(ss.str());
        }
    }

    off_t Lseek(int fd,  off_t offset, int whence, const std::string & file)
    { 
        off_t rc = lseek(fd, offset, whence);
        if (rc == (off_t)-1)
        {
            std::stringstream ss;
            ss << "Error during lseek() on " <<  file 
               << ",fd = " << fd << ",offset = " << offset << ",errno = " << errno;
            throw std::runtime_error(ss.str());
        }
        return rc;
    }

    int Open(const std::string & filepath, int flags, mode_t mode=0)
    {
        int fd = open(filepath.c_str(), flags, mode);
        if (fd == -1)
        {
            std::stringstream ss;
            ss << "Error during open() on " << filepath
               << ",fd = " << fd << ",flags= " << flags << ",mode=" << mode
               << ",errno="  << errno;
            throw std::runtime_error(ss.str());
        }
        return fd;
    }


    /* A node in the HNSW graph contains the vector and links.
     * We distinguish between :-
     * Full Node flush - New or Updated node, where vector also needs to be
     * flushed to disk -> m_nodeUpdates[]
     *
     * Node Links Level0 flush - Only the links (or edges list) has to tbe flushed
     * to disk (because the node's links got updated due to another vector insert).
     *
     * Node Links Level > 0 flush - A very low number of nodes will have level1,
     * level2, level3 ... links updated.
     */
    void addNodeToFlushList(tableint id) 
    {
        unsigned int index = rand() % FLUSH_LIST_PARTS;
        std::unique_lock <std::mutex> locklist(m_flushListMutex[index]);
        m_nodeUpdates[index].insert(id);
    }
    void addNodeLinksLevel0ToFlushList(tableint id) 
    {
        unsigned int index = rand() % FLUSH_LIST_PARTS;
        std::unique_lock <std::mutex> locklist(m_flushListMutex[index]);
        m_nodeLinksLevel0Updates[index].insert(id);
    }
    void addNodeLinksLevel0ToFlushList(std::set<tableint> & ids) 
    {
        unsigned int index = rand() % FLUSH_LIST_PARTS;
        std::unique_lock <std::mutex> locklist(m_flushListMutex[index]);
        for (auto id : ids)
          m_nodeLinksLevel0Updates[index].insert(id);
    }
    void addNodeLinksLevelGt0ToFlushList(tableint id, int level)
    {
        unsigned int index = rand() % FLUSH_LIST_PARTS;
        std::unique_lock <std::mutex> locklist(m_flushListMutex[index]);
        m_nodeLinksLevelGt0Updates[index].insert(id);
    }
    void addNodeLinksLevelGt0ToFlushList(std::set<tableint> & ids, int level)
    {
        (void)level;
        unsigned int index = rand() % FLUSH_LIST_PARTS;
        std::unique_lock <std::mutex> locklist(m_flushListMutex[index]);
        for (auto id : ids)
            m_nodeLinksLevelGt0Updates[index].insert(id);
    }

    /* clearFlushList() - clear the "dirty" nodes lists after a checkpoint.*/
    void clearFlushList()
    {
        for (int i = 0; i < FLUSH_LIST_PARTS; i++)
        {
            std::unique_lock <std::mutex> locklist(m_flushListMutex[i]);
            m_nodeUpdates[i].clear();
            m_nodeLinksLevel0Updates[i].clear();
            m_nodeLinksLevelGt0Updates[i].clear();
        }
    }

    /* restoreFlushLists() - put back node ids a checkpoint took with
     * dirtyNodes() + clearFlushList() and then failed to store. */
    void restoreFlushLists(const std::set<tableint> &full,
                           const std::set<tableint> &level0,
                           const std::set<tableint> &upper)
    {
        std::unique_lock <std::mutex> locklist(m_flushListMutex[0]);
        m_nodeUpdates[0].insert(full.begin(), full.end());
        m_nodeLinksLevel0Updates[0].insert(level0.begin(), level0.end());
        m_nodeLinksLevelGt0Updates[0].insert(upper.begin(), upper.end());
    }

    /* dirtyNodes() - the nodes changed since the flush lists were last
     * cleared: whole nodes (new, or a new vector), level-0 links only, and
     * upper-level links (RFC-005 4.4: the checkpoint's write set). */
    void dirtyNodes(std::set<tableint> &full, std::set<tableint> &level0,
                    std::set<tableint> &upper)
    {
        for (int i = 0; i < FLUSH_LIST_PARTS; i++)
        {
            std::unique_lock <std::mutex> locklist(m_flushListMutex[i]);
            full.insert(m_nodeUpdates[i].begin(), m_nodeUpdates[i].end());
            level0.insert(m_nodeLinksLevel0Updates[i].begin(),
                          m_nodeLinksLevel0Updates[i].end());
            upper.insert(m_nodeLinksLevelGt0Updates[i].begin(),
                         m_nodeLinksLevelGt0Updates[i].end());
        }
    }

    typedef enum
    {
        CKPT_BEGIN_INCR_PASS1  = 10001,
        CKPT_END_INCR_PASS1    = 10002,
        CKPT_BEGIN_INCR_PASS2  = 10003,
        CKPT_END_INCR_PASS2    = 10004,
        CKPT_BEGIN_FULL_WRITE  = 10005,
        CKPT_END_FULL_WRITE    = 10006,
        CKPT_CONSISTENT        = 11000
    } CheckPointState;

    /* Closes a descriptor that an exception would otherwise leave open: a
     * save that fails is tried again, in a server that keeps running. Set
     * fd to -1 before the checked Close() of the normal path. */
    struct FdGuard {
        int fd = -1;
        ~FdGuard() {
            if (fd >= 0)
                close(fd);
        }
    };

    void CreateStatusFile(const std::string & hnswFile)
    {
        std::string statusFileName = hnswFile + ".status";
        char buf[512];

        int ckptf = Open(statusFileName.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        FdGuard guard;
        guard.fd = ckptf;
        memset(buf, '.', sizeof(buf));
        Write(ckptf, buf, sizeof(buf), statusFileName, __LINE__);
        Fsync(ckptf, statusFileName);
        guard.fd = -1;  // Close() closes it, also when it throws
        Close(ckptf, statusFileName);
    }

    /* MoveBackCheckPointStatus() - Replace an incompleted checkpoint record
     * with the earlier consistent checkpoint record. This routine is called
     * at end of successful recovery.
     */
    void MoveBackCheckPointStatus(const std::string & hnswFile)
    {
        std::string statusFileName = hnswFile + ".status";
        char buf1[256], buf2[256];

        int stfd = Open(statusFileName.c_str(), O_RDWR);
        Read(stfd, buf1, sizeof(buf1), statusFileName, __LINE__);
        Read(stfd, buf2, sizeof(buf2), statusFileName, __LINE__);
        Close(stfd, statusFileName);

        char *p = strchr(buf1, '|');
        *p = 0;
        string logr1(buf1);

        p = strchr(buf2, '|');
        *p = 0;
        string logr2(buf2);

        MyVectorOptions vo1(logr1);
        string status1 = vo1.getOption("status");
        string ckptid1 = vo1.getOption("ckptid");
        CheckPointState cs1 = static_cast<CheckPointState>(atoi(status1.c_str()));

        MyVectorOptions vo2(logr2);
        string status2 = vo2.getOption("status");
        string ckptid2 = vo2.getOption("ckptid");
        CheckPointState cs2 = static_cast<CheckPointState>(atoi(status2.c_str()));

        /* The record being restored is the one the files correspond to. */
        m_exportGen = vo2.getOption("export");
        if (cs1 == CKPT_CONSISTENT || cs2 != CKPT_CONSISTENT)
        {
            /// TODO
            throw std::runtime_error("Internal error #1 in MoveBackCheckPointStatus.");
        }

        setCheckPointId(ckptid2);
        setCheckPointComplete(hnswFile);
        /* setCheckPointComplete() forgets the id once it is written. The
         * loader needs it: it is where the index follows the binlog from. */
        setCheckPointId(ckptid2);
    }

    void makeIndexConsistent(const std::string & hnswFile, bool & consistent,
                             size_t & outts)
    {
        /// ckptid=Checkpoint:binlog:binlog.000516:6761
        std::string statusFileName = hnswFile + ".status";
        char buf1[256], buf2[256];

        consistent = false;
        outts = 0;

        int stfd = Open(statusFileName.c_str(), O_RDWR);
        Read(stfd, buf1, sizeof(buf1), statusFileName, __LINE__);
        Read(stfd, buf2, sizeof(buf2), statusFileName, __LINE__);
        Close(stfd, statusFileName);

        char *p = strchr(buf1, '|');
        *p = 0;
        string logr1(buf1);
        // split the status line into kv
        MyVectorOptions vo(logr1);
        string status = vo.getOption("status");
        string ckptid = vo.getOption("ckptid");
        m_exportGen = vo.getOption("export");
        MYVEC_LOG_DEBUG("makeIndexConsistent %s, current checkpoint status : %s %s",
                    hnswFile.c_str(), status.c_str(), ckptid.c_str());

        CheckPointState cs = static_cast<CheckPointState>(atoi(status.c_str()));

        if (cs == CKPT_CONSISTENT)
        {
            MYVEC_LOG_INFO("HNSW index %s is consistent.", hnswFile.c_str());
            setCheckPointId(ckptid);
            consistent = true;
        }

      // Check if it was a interrupted full-write, recovery is not possible.
      if (cs == CKPT_BEGIN_FULL_WRITE) {
        MYVEC_LOG_ERROR("HNSW Index %s is not succesfully saved to disk,"
                    "this index needs to be rebuilt and saved.",
                    hnswFile.c_str());
        deleteIndexFiles(hnswFile);
        consistent = false;
        setCheckPointId(); // reset
      }

      if (cs == CKPT_BEGIN_INCR_PASS1 || cs == CKPT_END_INCR_PASS1) {
        // Recovery not needed, just delete the temp file
        MYVEC_LOG_WARN("Flush of HNSW index %s was interrupted, rolling back "
                      "writes to open the index.", hnswFile.c_str());
        std::string filename = hnswFile + ".ckpt.state";
        unlink(filename.c_str());
        MoveBackCheckPointStatus(hnswFile);
        consistent = true;
      }

      // Needs recovery.
      if (cs == CKPT_BEGIN_INCR_PASS2) {
        MYVEC_LOG_WARN("Flush of HNSW index %s was interrupted, crash "
                      "recovery is required.", hnswFile.c_str());
        setCheckPointId(ckptid);
        doRecovery(hnswFile);
        setCheckPointId(ckptid);  // doRecovery() ends by forgetting it, see below
        consistent = true;
      }

      if (cs == CKPT_END_INCR_PASS2 || cs == CKPT_END_FULL_WRITE) {
        MYVEC_LOG_WARN("Flush of HNSW index %s had completed, recovery "
                      "not required.", hnswFile.c_str());
        setCheckPointId(ckptid);
        setCheckPointComplete(hnswFile);
        setCheckPointId(ckptid);
        consistent = true;
      }

      /* Every branch that leaves the index consistent must also leave its
       * checkpoint id set: the caller reads the binlog position (or refresh
       * timestamp) the index stands at from it. The recovery branches used
       * to return with the id reset by setCheckPointComplete(), so after a
       * checkpoint interrupted by a crash the index was loaded with no
       * position, and every later row change was skipped as "older" until
       * the next restart (#327). */
      return;
      
    } // makeIndexConsistent()

    void deleteIndexFiles(const std::string &hnswFile) {
      MYVEC_LOG_WARN("Deleting all files of HNSW index %s.", hnswFile.c_str());
      std::string filename = hnswFile;
      unlink(filename.c_str());
      filename = hnswFile + ".status";
      unlink(filename.c_str());
      filename = hnswFile + ".links";
      unlink(filename.c_str());
      filename = hnswFile + ".links.data";
      unlink(filename.c_str());
      filename = hnswFile + ".ckpt.state";
      unlink(filename.c_str());
    }

    void WriteCheckPointStatus(const std::string &hnswFile,
                               CheckPointState status)
      {
        std::string statusFileName = hnswFile + ".status";
        char buf[512];
        int ckptf = -1;

        memset(buf, '.', sizeof(buf));
        try {
          ckptf = Open(statusFileName.c_str(), O_RDWR);
        }
        catch (...) {
          CreateStatusFile(hnswFile);
          ckptf = Open(statusFileName.c_str(), O_RDWR);
        }
        FdGuard guard;
        guard.fd = ckptf;

        Read(ckptf, buf, sizeof(buf), statusFileName, __LINE__);

        if (status == CKPT_BEGIN_INCR_PASS1 ||
            status == CKPT_BEGIN_FULL_WRITE) {
          memset(&buf[256], '.', 256);
          memcpy(&buf[256], &buf[0], 256); // shift and stash the current ckpt
        }

        struct timeval tv;
        gettimeofday(&tv, nullptr);
        char *ts = ctime((const time_t *)&tv.tv_sec);
        std::string tstr(ts, strlen(ts) - 1);

        std::stringstream ss;
        ss << "time=" << tstr  << ",ts=" << tv.tv_sec << ":" << tv.tv_usec
           << ",ckptid=" << getCheckPointId();
        /* RFC-005 4.11: which stored generation these files were written for,
         * if the index has (or had) a row in myvector.index_meta. */
        if (!m_exportGen.empty())
          ss << ",export=" << m_exportGen;
        ss << ",status=" << status << "|";
        /* A record has a 256-byte slot; a longer one would run into the
         * slot of the previous checkpoint. */
        if (ss.str().length() > 256) {
          guard.fd = -1;
          Close(ckptf, statusFileName);
          throw std::runtime_error("checkpoint record of " + statusFileName +
                                   " is longer than 256 bytes");
        }

        memset(&buf[0], '.', 256);
        memcpy(buf, ss.str().c_str(), ss.str().length());

        MYVEC_LOG_WARN("CheckPoint line = %s", ss.str().c_str());

        Lseek(ckptf, 0, SEEK_SET, statusFileName);

        Write(ckptf, buf, sizeof(buf), statusFileName, __LINE__);

        Fsync(ckptf, statusFileName);
        guard.fd = -1;  // Close() closes it, also when it throws
        Close(ckptf, statusFileName);

      }

    const unsigned int FLUSH_OP_FULL_NODE         = 1;
    const unsigned int FLUSH_OP_LEVEL0_LINKS      = 2;
    const unsigned int FLUSH_OP_LEVEL_GT_0_LINKS  = 3;
    const unsigned int HNSW_FILE_METADATA_SIZE    = 96;


    std::mutex                                m_flushListMutex[FLUSH_LIST_PARTS];
    std::set<tableint>                        m_nodeUpdates[FLUSH_LIST_PARTS];
    std::set<tableint>                        m_nodeLinksLevel0Updates[FLUSH_LIST_PARTS];
    std::set<tableint>                        m_nodeLinksLevelGt0Updates[FLUSH_LIST_PARTS];
    std::unordered_map<tableint, size_t>      m_linksOffsetsInFile;
    std::string                               m_checkPointId;
    std::string                               m_exportGen;  ///< "" or a generation number

    /* The export generation a saved index's files carry, without loading
     * them: true if the status record says the files can be loaded, as they
     * are or after the recovery a load does for an interrupted checkpoint
     * (every record of an index carries the same generation). An interrupted
     * full write can't be. */
    static bool readExportGen(const std::string &hnswFile, std::string *gen) {
        char buf[257];
        FILE *f = fopen((hnswFile + ".status").c_str(), "rb");
        if (f == nullptr)
            return false;
        size_t n = fread(buf, 1, 256, f);
        fclose(f);
        buf[n] = 0;
        char *p = strchr(buf, '|');
        if (p == nullptr)
            return false;
        *p = 0;
        MyVectorOptions vo{std::string(buf)};
        *gen = vo.getOption("export");
        const int cs = atoi(vo.getOption("status").c_str());
        /* END_INCR_PASS2 too: the loader takes that checkpoint as complete. */
        return cs == CKPT_CONSISTENT || cs == CKPT_BEGIN_INCR_PASS1 ||
               cs == CKPT_END_INCR_PASS1 || cs == CKPT_BEGIN_INCR_PASS2 ||
               cs == CKPT_END_INCR_PASS2;
    }

    std::string getExportGen() const { return m_exportGen; }
    void setExportGen(const std::string &g) { m_exportGen = g; }
    /* Rewrite the status record of consistent files with the current export
     * generation; the checkpoint id must be the one the files stand at. */
    void writeExportGen(const std::string &hnswFile, const std::string &ckptid) {
        setCheckPointId(ckptid);
        setCheckPointComplete(hnswFile);
        setCheckPointId(ckptid);
    }

    void doCheckPoint(const std::string &hnswFileName)
    {
   /* 
    * 0. CreateOrOpenFile(m_name.hnsw.ckpt);
    * 1. Write(ckptString_Step1) to file
    * 2. fsync(file);
    * 3. open() checkpoint state file;
    * 4. Write all updatedNodes and all updatedLinksNodes to file - 10MB
    * 5. fsync(file)
    * 6. Write(ckptString_Step1_Complete) to ckpt file
    * 7. fsync(ckpt_file);
    * 8. Write all updatedNodes/updatedLinksNodes to real hnsw file in-place
    * 9. fsync(hnsw file);
    *10. Write(ckptString_Complete) to ckpt file
    *11. Delete m_name.hnsw.ckpt.state file
  */

    WriteCheckPointStatus(hnswFileName, CKPT_BEGIN_INCR_PASS1);

    std::string ckptFileName = hnswFileName + ".ckpt.state";

    int ckptFile = Open(ckptFileName.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600); // new

    /* First merge all the partitioned lists into single set - automatic
     * duplicate removal due to set<>
     */
    std::set<tableint> mx_nodeUpdates;
    std::set<tableint> mx_nodeLinksLevel0Updates;
    std::set<tableint> mx_nodeLinksLevelGt0Updates;

    for (int i = 0; i < FLUSH_LIST_PARTS; i++) {
      mx_nodeUpdates.insert(m_nodeUpdates[i].begin(), m_nodeUpdates[i].end());
      mx_nodeLinksLevel0Updates.insert(m_nodeLinksLevel0Updates[i].begin(), m_nodeLinksLevel0Updates[i].end());
      mx_nodeLinksLevelGt0Updates.insert(m_nodeLinksLevelGt0Updates[i].begin(), m_nodeLinksLevelGt0Updates[i].end());
    }


    saveIndexHeader(ckptFile, ckptFileName);

    /* Next is the scope or size of this checkpoint. */
    size_t s = mx_nodeUpdates.size();
    Write(ckptFile, &s, sizeof(s), ckptFileName, __LINE__);
    s = mx_nodeLinksLevel0Updates.size();
    Write(ckptFile, &s, sizeof(s), ckptFileName, __LINE__);
    s = mx_nodeLinksLevelGt0Updates.size();
    Write(ckptFile, &s, sizeof(s), ckptFileName, __LINE__);

    MYVEC_LOG_DEBUG("Flush List Sizes (%lu) (%lu) (%lu).", mx_nodeUpdates.size(),
                mx_nodeLinksLevel0Updates.size(), mx_nodeLinksLevelGt0Updates.size());

    // Sort the flush lists in NodeID order - already done in ordered_set<>

    for (auto nodeId : mx_nodeUpdates) {
        Write(ckptFile, &nodeId, sizeof(nodeId), ckptFileName, __LINE__);
        unsigned int sz = size_data_per_element_;
        Write(ckptFile, &sz, sizeof(sz), ckptFileName, __LINE__);

        char *nodeVectorAndLevel0Links = getDataByInternalId(nodeId);
        Write(ckptFile, nodeVectorAndLevel0Links, size_data_per_element_,
              ckptFileName, __LINE__);

        unsigned int linkListSizeLevelGt0 =
          element_levels_[nodeId] > 0 ? size_links_per_element_ * element_levels_[nodeId] : 0;
        Write(ckptFile, &linkListSizeLevelGt0, sizeof(linkListSizeLevelGt0),
              ckptFileName, __LINE__);
        if (linkListSizeLevelGt0) {
          Write(ckptFile, linkLists_[nodeId], linkListSizeLevelGt0,
                ckptFileName, __LINE__);
        }
    } // full node flush - vector data + level 0 links and higher level links


    for (auto nodeId : mx_nodeLinksLevel0Updates) {
        unsigned int sz = size_links_level0_;
        Write(ckptFile, &nodeId, sizeof(nodeId), ckptFileName, __LINE__);
        Write(ckptFile, &sz, sizeof(sz), ckptFileName, __LINE__);

        char *level0Links = (char *)get_linklist0(nodeId);
        Write(ckptFile, level0Links, size_links_level0_, ckptFileName, __LINE__);
    } // level = 0 links

    for (auto nodeId : mx_nodeLinksLevelGt0Updates) {
        unsigned int linkListSize =
          element_levels_[nodeId] > 0 ? size_links_per_element_ * element_levels_[nodeId] : 0;

        if (linkListSize) {
          Write(ckptFile, &nodeId, sizeof(nodeId), ckptFileName, __LINE__);
          Write(ckptFile, &linkListSize, sizeof(linkListSize), ckptFileName, __LINE__);
          Write(ckptFile, linkLists_[nodeId], linkListSize, ckptFileName, __LINE__);
        }
        else {
          throw std::runtime_error("checkpoint internal error #1");
        }
    } // level >= 1 links

    Fsync(ckptFile, ckptFileName);

    DBUG_EXECUTE_IF("simulate_vector_crash", DBUG_ABORT());

    Close(ckptFile, ckptFileName);
    
    WriteCheckPointStatus(hnswFileName, CKPT_END_INCR_PASS1);

    /* All incremental state has been saved to ckpt file. Now we write to
     * the "real" HNSW index files.
     */
    
    WriteCheckPointStatus(hnswFileName, CKPT_BEGIN_INCR_PASS2);

    // Step 2 - Write to real hnsw index file now
    int hnswFile = Open(hnswFileName.c_str(), O_RDWR | O_CREAT, 0600);

    saveIndexHeader(hnswFile, hnswFileName);

    for (auto nodeId : mx_nodeUpdates) {
        //char *nodeVectorAndLevel0Links = getDataByInternalId(nodeId);
        char *nodeVectorAndLevel0Links = (char *)get_linklist0(nodeId);
        
        size_t ofs = (nodeVectorAndLevel0Links - data_level0_memory_) + HNSW_FILE_METADATA_SIZE;
        Lseek(hnswFile, ofs, SEEK_SET, hnswFileName);

        Write(hnswFile, nodeVectorAndLevel0Links, size_data_per_element_,
              hnswFileName, __LINE__);

        unsigned int linkListSizeLevelGt0 =
          element_levels_[nodeId] > 0 ? size_links_per_element_ * element_levels_[nodeId] : 0;
        if (linkListSizeLevelGt0)
           mx_nodeLinksLevelGt0Updates.insert(nodeId); // defer pattern!
    } // full node - vector data, level 0 links and higher level links


    for (auto nodeId : mx_nodeLinksLevel0Updates) {
        // check if this node level0 update is already processed above
        if (mx_nodeUpdates.find(nodeId) != mx_nodeUpdates.end()) continue;

        char *level0Links = (char *)get_linklist0(nodeId);
        size_t ofs = (level0Links - data_level0_memory_) + HNSW_FILE_METADATA_SIZE;
        Lseek(hnswFile, ofs, SEEK_SET, hnswFileName);
        Write(hnswFile, level0Links, size_links_level0_, hnswFileName, __LINE__);
        /// MYVEC_LOG_DEBUG("Write level0 links of %lu at %lu.", nodeId, ofs);
    }

    Fsync(hnswFile, hnswFileName);

    Close(hnswFile, hnswFileName);

    std::string linksLocation = hnswFileName + ".links";
    std::string linksDataLocation = hnswFileName + ".links.data";
    
    int linksDirOutput  = Open(linksLocation.c_str(), O_RDWR | O_CREAT, 0600);
    int linksDataOutput = Open(linksDataLocation.c_str(), O_RDWR | O_CREAT, 0600);

    for (auto nodeId : mx_nodeLinksLevelGt0Updates) {
        unsigned int linkListSize =
          element_levels_[nodeId] > 0 ? size_links_per_element_ * element_levels_[nodeId] : 0;
        if (linkListSize) {
            /* A node already in the files is rewritten in place; a new one
             * gets a directory entry and its links at the end of the data
             * file. "Already in the files" is whether the node is in the
             * offsets map, not whether its offset is non-zero: the first node
             * of the data file is at offset 0, and treating that as "new"
             * appended a second copy of its links with no directory entry,
             * after which every node added later was read from the wrong
             * place at the next load. */
            auto known = m_linksOffsetsInFile.find(nodeId);
            if (known == m_linksOffsetsInFile.end()) {
              Lseek(linksDirOutput, 0, SEEK_END, linksLocation);
              Write(linksDirOutput, &nodeId, sizeof(nodeId),
                    linksLocation, __LINE__);
              Write(linksDirOutput, &linkListSize, sizeof(linkListSize), 
                    linksLocation, __LINE__);
              m_linksOffsetsInFile[nodeId] =
                  Lseek(linksDataOutput, 0, SEEK_END, linksDataLocation);
            }
            else {
              Lseek(linksDataOutput, known->second, SEEK_SET, linksDataLocation);
            }
            Write(linksDataOutput, linkLists_[nodeId], linkListSize, linksDataLocation, __LINE__);
        }
    } // for Gt0 updates

    Fsync(linksDirOutput, linksLocation);
    Fsync(linksDataOutput, linksDataLocation);

    Close(linksDirOutput, linksLocation);
    Close(linksDataOutput, linksDataLocation);

    WriteCheckPointStatus(hnswFileName, CKPT_END_INCR_PASS2);

    setCheckPointComplete(hnswFileName);

    // ckpt file is not needed any more.

    } // doCheckPoint()

    void doRecovery(const std::string &hnswFileName) {

      /* Don't touch the checkpoint status file. We just "replay" the
       * previous checkpoint and mark the index consistent on completion.
       * If we crash during recovery, then the process is just repeated
       * again from start.
       */
    
      std::string ckptFileName = hnswFileName + ".ckpt.state";
      int ckptFile = Open(ckptFileName.c_str(), O_RDWR);
      int hnswFile = Open(hnswFileName.c_str(), O_RDWR);
      
      //read all the metadata fields first - directly into members
      readIndexHeader(ckptFile);

      saveIndexHeader(hnswFile, hnswFileName);

      cur_element_count = 0; // IMPORTANT

      size_t nodeCount = 0, nodeLevel0LinksCount = 0, nodeLevelGt0LinksCount = 0;

      Read(ckptFile, &nodeCount, sizeof(nodeCount), ckptFileName, __LINE__);
      Read(ckptFile, &nodeLevel0LinksCount, sizeof(nodeLevel0LinksCount),
           ckptFileName, __LINE__);
      Read(ckptFile, &nodeLevelGt0LinksCount, sizeof(nodeLevelGt0LinksCount),
           ckptFileName, __LINE__);

      MYVEC_LOG_DEBUG("Recovery of %s, nodeCount=%lu,level0Links=%lu,levelGt0Links=%lu.",
                  hnswFileName.c_str(), nodeCount, nodeLevel0LinksCount,
                  nodeLevelGt0LinksCount);
 
      unsigned char *rdbuf = new unsigned char [65536];

      std::map<tableint, std::vector<unsigned char>> levelGt0NodesLists;

      for (size_t i = 0; i < nodeCount; i++) {
        tableint nodeId;
        unsigned int sz;
        
        Read(ckptFile, &nodeId, sizeof(nodeId), ckptFileName, __LINE__);
        Read(ckptFile, &sz, sizeof(sz), ckptFileName, __LINE__);

        Read(ckptFile, rdbuf, sz, ckptFileName, __LINE__);

        size_t ofs = (nodeId * size_data_per_element_) + offsetData_ +
                        HNSW_FILE_METADATA_SIZE;

        Lseek(hnswFile, ofs, SEEK_SET, hnswFileName);
        Write(hnswFile, rdbuf, sz, hnswFileName, __LINE__);
	
        unsigned int listsz = 0;
        Read(ckptFile, &listsz, sizeof(listsz), ckptFileName, __LINE__);
        if (listsz) {
          Read(ckptFile, rdbuf, listsz, ckptFileName, __LINE__);
          std::vector<unsigned char> saveList(rdbuf, rdbuf + listsz);
          levelGt0NodesLists[nodeId] = saveList; // stash for later
        }
      }

      for (size_t i = 0; i < nodeLevel0LinksCount; i++) {
        tableint nodeId;
        unsigned int listsz;

        Read(ckptFile, &nodeId, sizeof(nodeId), ckptFileName, __LINE__);
        Read(ckptFile, &listsz, sizeof(listsz), ckptFileName, __LINE__);

        Read(ckptFile, rdbuf, listsz, ckptFileName, __LINE__);

        size_t ofs = (nodeId * size_data_per_element_) + offsetLevel0_ + 
                        HNSW_FILE_METADATA_SIZE;

        Lseek(hnswFile, ofs, SEEK_SET, hnswFileName);
        Write(hnswFile, rdbuf, listsz, hnswFileName, __LINE__);
      }

      for (size_t i = 0; i < nodeLevelGt0LinksCount; i++) {
        tableint nodeId;
        unsigned int listsz;
        
        Read(ckptFile, &nodeId, sizeof(nodeId), ckptFileName, __LINE__);
        Read(ckptFile, &listsz, sizeof(listsz), ckptFileName, __LINE__);
        
        Read(ckptFile, rdbuf, listsz, ckptFileName, __LINE__);
        
        std::vector<unsigned char> saveList(rdbuf, rdbuf + listsz);
        levelGt0NodesLists[nodeId] = saveList;
      }

      std::string linksLocation = hnswFileName + ".links";
      std::string linksDataLocation = hnswFileName + ".links.data";

      // Restarting after crash - read & load the offsets map for links gt 0
      size_t current_data_pos = 0;
      size_t dirEntries = 0;
      std::map<tableint, size_t> gt0linksOffsetsInFile; // temporary
      std::ifstream inputLinksDir(linksLocation, std::ios::binary);
      while (inputLinksDir.good()) {
            unsigned int nodeID = 0,linkListSize = 0;
            readBinaryPOD(inputLinksDir, nodeID);
            readBinaryPOD(inputLinksDir, linkListSize);
            if (!inputLinksDir.good() || !linkListSize)
              break;  // end of the directory, not an entry for node 0
            
            gt0linksOffsetsInFile[nodeID] = current_data_pos;
            current_data_pos = current_data_pos + linkListSize;
            dirEntries++;
      }
      inputLinksDir.close();

      // Now write the levels > 0 links to specific files
    
      int linksDirOutput  = Open(linksLocation.c_str(), O_RDWR);
      int linksDataOutput = Open(linksDataLocation.c_str(), O_RDWR);

      /* The interrupted pass 2 appended a directory entry and then a list
       * for each new node, and synced both files only at its end. After a
       * host crash either file can end with a part of that: a list with no
       * directory entry, or half an entry. This replay appends the new nodes
       * again, so first cut both files back to what the directory's whole
       * entries account for; otherwise the data file ends up longer than its
       * directory says, which the loader refuses. */
      if (ftruncate(linksDirOutput,
                    (off_t)(dirEntries * 2 * sizeof(unsigned int))) != 0 ||
          ftruncate(linksDataOutput, (off_t)current_data_pos) != 0)
          throw std::runtime_error("Index recovery failed: cannot truncate the "
                                   "links files to their last complete entry");

      /* ordered map is important for levelGt0NodesLists */

      Lseek(linksDirOutput, 0, SEEK_SET, linksLocation);
      for (auto iter : levelGt0NodesLists) { 
        tableint nodeId = iter.first;
        unsigned int linkListSize = iter.second.size();
        if (linkListSize) {
            /* As in doCheckPoint(): in the map means in the files, whatever
             * the offset (the first node's is 0). */
            auto known = gt0linksOffsetsInFile.find(nodeId);
            if (known == gt0linksOffsetsInFile.end()) {
              // First time addition of this node - ordered map is key
              Lseek(linksDirOutput, 0, SEEK_END, linksLocation);
              Write(linksDirOutput, &nodeId, sizeof(nodeId),
                    linksLocation, __LINE__);
              Write(linksDirOutput, &linkListSize, sizeof(linkListSize), 
                    linksLocation, __LINE__);
              gt0linksOffsetsInFile[nodeId] =
                  Lseek(linksDataOutput, 0, SEEK_END, linksDataLocation);
            }
            else {
              Lseek(linksDataOutput, known->second, SEEK_SET, linksDataLocation);
            }
            std::vector<unsigned char> li = iter.second;
            Write(linksDataOutput, li.data(), linkListSize, linksDataLocation, __LINE__);
        }
      } // for Gt0 updates - ordered map

      Fsync(linksDirOutput, linksLocation);

      Fsync(linksDataOutput, linksDataLocation);

      Close(linksDirOutput, linksLocation);

      Close(linksDataOutput,linksDataLocation);

      Fsync(hnswFile, hnswFileName);

      Close(hnswFile, hnswFileName);

      Close(ckptFile, ckptFileName); // No writes, only read
      
      setCheckPointComplete(hnswFileName); // Recovery complete, mark CONSISTENT

      delete[] rdbuf;
      
    } // doRecovery()

    size_t indexFileMetadataSize() const {
        size_t size = 0;
        size += sizeof(offsetLevel0_);
        size += sizeof(max_elements_);
        size += sizeof(cur_element_count);
        size += sizeof(size_data_per_element_);
        size += sizeof(label_offset_);
        size += sizeof(offsetData_);
        size += sizeof(maxlevel_);
        size += sizeof(enterpoint_node_);
        size += sizeof(maxM_);

        size += sizeof(maxM0_);
        size += sizeof(M_);
        size += sizeof(mult_);
        size += sizeof(ef_construction_);

        return size;
    }
    
    size_t indexFileSize() const {
        size_t size = indexFileMetadataSize();

        size += cur_element_count * size_data_per_element_;

        for (size_t i = 0; i < cur_element_count; i++) {
            unsigned int linkListSize = element_levels_[i] > 0 ? size_links_per_element_ * element_levels_[i] : 0;
            size += sizeof(linkListSize);
            size += linkListSize;
        }
        return size;
    }

    void saveIndexHeader(int hnswFile, const std::string & filename) {

        Write(hnswFile, &offsetLevel0_, sizeof(offsetLevel0_), filename, __LINE__);
        Write(hnswFile, &max_elements_, sizeof(max_elements_), filename, __LINE__);
        Write(hnswFile, &cur_element_count, sizeof(cur_element_count), filename, __LINE__);
        Write(hnswFile, &size_data_per_element_, sizeof(size_data_per_element_), filename, __LINE__);
        Write(hnswFile, &label_offset_, sizeof(label_offset_), filename, __LINE__);
        Write(hnswFile, &offsetData_, sizeof(offsetData_), filename, __LINE__);
        Write(hnswFile, &maxlevel_, sizeof(maxlevel_), filename, __LINE__);
        Write(hnswFile, &enterpoint_node_, sizeof(enterpoint_node_), filename, __LINE__);
        Write(hnswFile, &maxM_, sizeof(maxM_), filename, __LINE__);
        Write(hnswFile, &maxM0_, sizeof(maxM0_), filename, __LINE__);
        Write(hnswFile, &M_, sizeof(M_), filename, __LINE__);
        Write(hnswFile, &mult_, sizeof(mult_), filename, __LINE__);
        Write(hnswFile, &ef_construction_, sizeof(ef_construction_), filename, __LINE__);
    }
    
    void readIndexHeader(int hnswFile) {
        Read(hnswFile, &offsetLevel0_, sizeof(offsetLevel0_), __FILE__, __LINE__);
        Read(hnswFile, &max_elements_, sizeof(max_elements_), __FILE__, __LINE__);
        Read(hnswFile, &cur_element_count, sizeof(cur_element_count), __FILE__, __LINE__);
        Read(hnswFile, &size_data_per_element_, sizeof(size_data_per_element_), __FILE__, __LINE__);
        Read(hnswFile, &label_offset_, sizeof(label_offset_), __FILE__, __LINE__);
        Read(hnswFile, &offsetData_, sizeof(offsetData_), __FILE__, __LINE__);
        Read(hnswFile, &maxlevel_, sizeof(maxlevel_), __FILE__, __LINE__);
        Read(hnswFile, &enterpoint_node_, sizeof(enterpoint_node_), __FILE__, __LINE__);
        Read(hnswFile, &maxM_, sizeof(maxM_), __FILE__, __LINE__);
        Read(hnswFile, &maxM0_, sizeof(maxM0_), __FILE__, __LINE__);
        Read(hnswFile, &M_, sizeof(M_), __FILE__, __LINE__);
        Read(hnswFile, &mult_, sizeof(mult_), __FILE__, __LINE__);
        Read(hnswFile, &ef_construction_, sizeof(ef_construction_), __FILE__, __LINE__);
    }

    void debug() {
      size_t c = cur_element_count;
      MYVEC_LOG_DEBUG("MaxElements = %lu, CurElements = %lu, SizePerElement = %lu"
                  "maxLevel = %lu, maxM = %lu, maxM0_ = %lu, M_  = %lu.",
                  max_elements_, c, size_data_per_element_,
                  maxlevel_, maxM_, maxM0_, M_);
      MYVEC_LOG_DEBUG("CheckPointId = %s.", m_checkPointId.c_str());
    }

    std::string getCheckPointId() const {
      return m_checkPointId;
    }

    void setCheckPointId() {
      m_checkPointId = "[Invalid]";
    }

    void setCheckPointId(const std::string &ck) {
      m_checkPointId = ck;
    } 

    void setCheckPointComplete(const std::string &hnswFileName) {
      WriteCheckPointStatus(hnswFileName, CKPT_CONSISTENT);
      clearFlushList();
      m_checkPointId = "[Invalid]";
    }

    void saveIndex(const std::string &hnswFileName) {
        /* Closed on every way out: a failed write throws, and a caller that
         * tries again (a checkpoint, a follower's export) would leave more
         * descriptors open each time. */
        FdGuard hnswGuard, linksGuard, linksDataGuard;
        WriteCheckPointStatus(hnswFileName, CKPT_BEGIN_FULL_WRITE);
        int hnswFile = Open(hnswFileName.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        hnswGuard.fd = hnswFile;

        saveIndexHeader(hnswFile, hnswFileName);

        // This write() could do GBs of data write. All vectors & all level0
        // links are written to disk by this single Write() call.
        //
        // This loop bypasses the Write() helper above (which throws on any failed or
        // short write) because a multi-GB write can legitimately return a short count
        // without error and needs to resume, not fail. A negative return (e.g. ENOSPC
        // partway through) used to just `break`, silently leaving the file truncated
        // while the caller went on to Fsync/Close/mark the checkpoint complete as if
        // the write had succeeded. Throw instead, matching every other write in this
        // file, so a real I/O failure is never mistaken for a successful save.
        size_t xx = cur_element_count;
        size_t wrc = 0, wc = (cur_element_count * size_data_per_element_);
        while (1) {
          ssize_t ret = write(hnswFile, &data_level0_memory_[wrc], wc);
          if (ret < 0) {
            int write_errno = errno;
            std::stringstream ss;
            ss << "Error writing " << wc << " bytes to " << hnswFileName
               << " at line " << __LINE__ << ",rc = " << ret << ",errno = " << write_errno;
            // Best-effort close: hnswFile was never handed to Close() on this path, so
            // it would otherwise leak on every failed write (e.g. every checkpoint
            // retry while the disk stays full). Ignore close()'s own result so a
            // second failure here does not mask the original write error.
            hnswGuard.fd = -1;
            close(hnswFile);
            throw std::runtime_error(ss.str());
          }
          wrc += ret;
          wc -= ret;
          if (!wc) break;
        }

        Fsync(hnswFile, hnswFileName);
        hnswGuard.fd = -1;  // Close() closes it, also when it throws
        Close(hnswFile, hnswFileName);

        std::string linksLocation = hnswFileName + ".links";
        int gt0LinksF = Open(linksLocation.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        linksGuard.fd = gt0LinksF;
        std::string linksDataLocation = hnswFileName + ".links.data";
        int gt0LinksDataF = Open(linksDataLocation.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        linksDataGuard.fd = gt0LinksDataF;

        /* The files now hold exactly these nodes, at these offsets: later
         * checkpoints rewrite them in place. (The map used to be filled only
         * by a load, so the first checkpoint after a build added every changed
         * node to the files a second time.) */
        m_linksOffsetsInFile.clear();
        size_t dataPos = 0;
        for (size_t i = 0; i < cur_element_count; i++) {
            unsigned int linkListSize = element_levels_[i] > 0 ? 
              (size_links_per_element_ * element_levels_[i]) : 0;
            if (linkListSize)
              MYVEC_LOG_DEBUG("Writing links of size %u for node %lu.", linkListSize, i);
            if (linkListSize) {
              unsigned int nodeID = i;
              Write(gt0LinksF, &nodeID, sizeof(nodeID), linksLocation, __LINE__);
              Write(gt0LinksF, &linkListSize, sizeof(linkListSize), linksLocation, __LINE__);

              Write(gt0LinksDataF, linkLists_[i], linkListSize, linksDataLocation, __LINE__);
              m_linksOffsetsInFile[nodeID] = dataPos;
              dataPos += linkListSize;
            }
        }
        Fsync(gt0LinksF, linksLocation);
        linksGuard.fd = -1;
        Close(gt0LinksF, linksLocation);

        Fsync(gt0LinksDataF, linksDataLocation);
        linksDataGuard.fd = -1;
        Close(gt0LinksDataF, linksDataLocation);
        
        WriteCheckPointStatus(hnswFileName, CKPT_END_FULL_WRITE);

        setCheckPointComplete(hnswFileName);
    } // saveIndex()


    /* Largest plausible graph level; the same ceiling for maxlevel_ and for a
     * node's number of upper-level link lists. */
    static constexpr int kMaxSaneLevel = 256;

    /* validateHeader - check the header fields of a saved index (read from a
     * file or from InnoDB storage, RFC-005) before they size any allocation,
     * and recompute the fields derived from maxM0_ and the space instead of
     * trusting them. Throws std::runtime_error. max_elements_i is a
     * caller-supplied floor for the capacity. */
    void validateHeader(SpaceInterface<dist_t> *s, size_t max_elements_i) {
        /* Every size/count field read above (and the three below) comes
         * straight from the file via readBinaryPOD, a raw stream read with no
         * validation whatsoever -- a corrupted or maliciously crafted header
         * must be rejected here, before it sizes any allocation or read
         * (audit run-1, Slice 4). cur_element_count must never exceed the
         * capacity data_level0_memory_ is about to be allocated with. */
        if (max_elements_ == 0 || cur_element_count > max_elements_)
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported "
                "(cur_element_count exceeds max_elements_)");

        // A caller-supplied floor lets the index grow beyond what was saved;
        // restores functionality the disabled block above used to provide.
        size_t max_elements = std::max(max_elements_, max_elements_i);
        max_elements_ = max_elements;

        /* Every internal id in this class (tableint) is a 32-bit unsigned
         * int, used as both an array index and a loop-counter comparison
         * bound throughout this file and hnswdisk.h (including clear()'s own
         * `for (tableint i = 0; i < cur_element_count; i++)`). A
         * max_elements_/cur_element_count beyond UINT_MAX would silently
         * wrap the counter on overflow, making that loop (now also reachable
         * mid-load via the catch block below) never terminate, independent
         * of any crafted value for the fields checked above (review of audit
         * run-1, Slice 4: PR #235). */
        if (max_elements > std::numeric_limits<tableint>::max())
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported "
                "(max_elements_ exceeds the internal id range)");

        /* Neither was validated before, yet both are dereferenced
         * unconditionally on the very first search after load whenever
         * cur_element_count > 0 (searchKnnEf's layer-descent loop indexes
         * get_linklist(enterpoint_node_, level) for level = maxlevel_ down
         * to 1, and reads getDataByInternalId(enterpoint_node_) before any
         * neighbor-id bound check in the function ever runs) -- bypassing
         * every other check this PR adds (review of audit run-1, Slice 4:
         * PR #235). maxlevel_ is the graph's top layer index, which for any
         * practical element count/M is at most a few dozen in expectation;
         * enterpoint_node_ must name an actual existing element. */
        /* An empty graph is saved with maxlevel_ = -1 (no entry point yet). */
        bool empty_sentinel = cur_element_count == 0 && maxlevel_ == -1;
        if ((maxlevel_ < 0 && !empty_sentinel) || maxlevel_ > kMaxSaneLevel)
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (maxlevel_ out of range)");
        if (cur_element_count > 0 && enterpoint_node_ >= cur_element_count)
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported "
                "(enterpoint_node_ out of range)");

        /* mult_ is never validated, yet every future INSERT's getRandomLevel
         * computes (int)(-log(uniform())*mult_): a NaN or non-positive value
         * makes that an undefined double-to-int conversion, corrupting
         * element_levels_/the resulting malloc size for that new element
         * (review of audit run-1, Slice 4: PR #235). revSize_ = 1.0/mult_
         * below also divides by it directly. */
        if (!(mult_ > 0.0) || !std::isfinite(mult_))
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (mult_ out of range)");

        data_size_ = s->get_data_size();
        fstdistfunc_ = s->get_dist_func();
        dist_func_param_ = s->get_dist_func_param();

        /* maxM0_/maxM_ are also untrusted file fields: size_links_level0_ /
         * size_links_per_element_ below multiply them by sizeof(tableint) and
         * add sizeof(linklistsizeint), so a maxM0_/maxM_ chosen to make that
         * wrap mod SIZE_MAX would make the consistency check just below pass
         * (an attacker controls both sides of it) while silently shrinking
         * the real per-element stride -- e.g. to 0 -- so a later, perfectly
         * ordinary INSERT's mutuallyConnectNewElement (hnswdisk.h), which
         * still uses the raw maxM0_/maxM_ as its neighbor-count ceiling,
         * writes far more neighbor ids than that stride's slot actually
         * holds (review of audit run-1, Slice 4: PR #235). */
        if (maxM0_ > (std::numeric_limits<size_t>::max() - sizeof(linklistsizeint)) /
                         sizeof(tableint) ||
            maxM_ > (std::numeric_limits<size_t>::max() - sizeof(linklistsizeint)) /
                        sizeof(tableint))
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (maxM0_/maxM_ overflow)");

        /* offsetData_/label_offset_/size_links_level0_ are pure functions of
         * maxM0_ and data_size_ (see the constructor's identical arithmetic),
         * never independent state -- so recompute them instead of trusting
         * the file's copies. A corrupted label_offset_ otherwise computes an
         * out-of-bounds address on every getExternalLabel()/setExternalLabel()
         * call, the latter reachable again from ordinary INSERT traffic via
         * the replace-deleted-element path, not just at load time (audit
         * run-1, Slice 4). offsetLevel0_ is likewise always 0 at creation
         * (never read back trustingly either) -- it also feeds address
         * arithmetic elsewhere.
         */
        offsetLevel0_ = 0;
        size_links_level0_ = maxM0_ * sizeof(tableint) + sizeof(linklistsizeint);
        offsetData_ = size_links_level0_;

        /* The maxM0_/maxM_ check above only guards the multiplication that
         * produces size_links_level0_; the two additions below are a second
         * place the same kind of wrap can happen (e.g. maxM0_ chosen just
         * under that check's limit still leaves size_links_level0_ close to
         * SIZE_MAX, and adding data_size_ can wrap it to a small value while
         * offsetData_, a plain assignment above, stays huge) -- an attacker
         * who controls both maxM0_ and the file's size_data_per_element_
         * could otherwise still pass the consistency check below with
         * offsetData_ corrupted (review of audit run-1, Slice 4: PR #235). */
        if (size_links_level0_ > std::numeric_limits<size_t>::max() - data_size_)
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (label_offset_ overflow)");
        label_offset_ = size_links_level0_ + data_size_;
        if (label_offset_ > std::numeric_limits<size_t>::max() - sizeof(labeltype))
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported "
                "(size_data_per_element_ overflow)");
        size_t expected_size_per_element = label_offset_ + sizeof(labeltype);
        if (size_data_per_element_ != expected_size_per_element)
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported "
                "(size_data_per_element_ inconsistent with maxM0_/data size)");

        if (max_elements_ > 0 &&
            size_data_per_element_ >
                (std::numeric_limits<size_t>::max() / max_elements_))
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (size overflow)");
    }

    /* allocateForLoad - allocate everything but data_level0_memory_ for a graph
     * of max_elements_ nodes, after validateHeader() and once
     * data_level0_memory_ holds cur_element_count records; register their labels
     * and give every node level 0 until setUpperLinks() says otherwise. */
    void allocateForLoad() {
        size_t max_elements = max_elements_;
        size_links_per_element_ = maxM_ * sizeof(tableint) + sizeof(linklistsizeint);

        std::vector<std::mutex>(max_elements).swap(link_list_locks_);
        std::vector<std::mutex>(MAX_LABEL_OPERATION_LOCKS).swap(label_op_locks_);

        visited_list_pool_.reset(new VisitedListPool(1, max_elements));

        linkLists_ = (char **) malloc(sizeof(void *) * max_elements);
        if (linkLists_ == nullptr)
            throw std::runtime_error("Not enough memory: loadIndex failed to allocate linklists");
        element_levels_ = std::vector<int>(max_elements);
        revSize_ = 1.0 / mult_;
        ef_ = 10;
        for (size_t i = 0; i < cur_element_count; i++) {
            label_lookup_[getExternalLabel(i)] = i;
            element_levels_[i] = 0;
            linkLists_[i] = nullptr;
        }

    }

    /* checkUpperLinks - reject a node id or link-list size that a real save
     * never writes, before anything is allocated from it. Throws
     * std::runtime_error. */
    void checkUpperLinks(size_t nodeID, size_t linkListSize) {
        /* nodeID comes straight from storage, with no bound check --
         * element_levels_ and linkLists_ are both allocated to exactly
         * max_elements entries, so an out-of-range nodeID here is an
         * out-of-bounds heap write (audit run-1, Slice 4). Bound against
         * cur_element_count, not max_elements: a real save never writes a link
         * record for a nodeID that is not an actual element, and clear() only
         * frees linkLists_[i] for i < cur_element_count, so an in-capacity but
         * out-of-count nodeID would otherwise malloc a buffer nothing ever frees
         * again (review of audit run-1, Slice 4: PR #235). */
        if (nodeID >= cur_element_count)
            throw std::runtime_error(
                "Index links file seems to be corrupted "
                "(nodeID out of range)");

        /* linkListSize is always a whole number of levels'-worth of neighbor
         * slots in a real save (size_links_per_element_ is the per-level
         * stride); a non-multiple either indicates corruption or -- since
         * element_levels_[nodeID] then truncates to 0 even though
         * linkLists_[nodeID] still gets a real allocation -- makes clear()'s own
         * `if (element_levels_[i] > 0) free(linkLists_[i])` cleanup loop skip
         * freeing it, leaking that buffer on every failed load/retry. Also
         * reject an implausibly large value (bounded by the same sane level
         * ceiling as maxlevel_) before anything is sized off it (review of
         * audit run-1, Slice 4: PR #235). */
        if (linkListSize == 0 || linkListSize % size_links_per_element_ != 0 ||
            linkListSize / size_links_per_element_ > (size_t)kMaxSaneLevel)
            throw std::runtime_error(
                "Index links file seems to be corrupted "
                "(linkListSize inconsistent with maxM_)");
    }

    /* setUpperLinks - install node nodeID's links of levels 1..L (len bytes,
     * L = len / size_links_per_element_), after checkUpperLinks(). Throws
     * std::runtime_error; the caller frees the graph with clear(). */
    void setUpperLinks(size_t nodeID, const char *links, size_t len) {
        checkUpperLinks(nodeID, len);
        element_levels_[nodeID] = (int)(len / size_links_per_element_);
        free(linkLists_[nodeID]);  // files written before the fix can list a node twice
        linkLists_[nodeID] = (char *) malloc(len);
        if (linkLists_[nodeID] == nullptr)
            throw std::runtime_error("Not enough memory: loadIndex failed to allocate linklist");
        memcpy(linkLists_[nodeID], links, len);
    }

    /* finishLoad - final consistency check and the deleted-node count, once
     * every node's links are in place. Throws std::runtime_error. */
    void finishLoad() {
        /* maxlevel_/enterpoint_node_ were already checked against
         * cur_element_count above, but that alone doesn't confirm the graph
         * data agrees with the claimed top level: a maxlevel_ naming a level
         * the entry point was never actually given a link list for (the
         * .links loop just above leaves element_levels_[i] at its default of
         * 0 for any node it never saw a record for) makes the next search's
         * layer-descent loop call get_linklist() against a null linkLists_
         * slot (review of audit run-1, Slice 4: PR #235). */
        if (cur_element_count > 0 && maxlevel_ > element_levels_[enterpoint_node_])
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported "
                "(maxlevel_ inconsistent with enterpoint_node_'s real level)");

        for (size_t i = 0; i < cur_element_count; i++) {
            if (isMarkedDeleted(i)) {
                num_deleted_ += 1;
                if (allow_replace_deleted_) deleted_elements.insert(i);
            }
        }

    }

    void loadIndex(const std::string &location, SpaceInterface<dist_t> *s, size_t max_elements_i = 0) {
        size_t ts = 0;
        bool bConsistent = true;
        makeIndexConsistent(location, bConsistent, ts);
        std::ifstream input(location, std::ios::binary);

        if (!input.is_open())
            throw std::runtime_error("Cannot open file");

        clear();
        // get file size:
        input.seekg(0, input.end);
        std::streampos total_filesize = input.tellg();
        input.seekg(0, input.beg);

        readBinaryPOD(input, offsetLevel0_);
        readBinaryPOD(input, max_elements_);
        readBinaryPOD(input, cur_element_count);
        readBinaryPOD(input, size_data_per_element_);
        readBinaryPOD(input, label_offset_);  // recomputed by validateHeader()
        readBinaryPOD(input, offsetData_);    // recomputed by validateHeader()
        readBinaryPOD(input, maxlevel_);
        readBinaryPOD(input, enterpoint_node_);
        readBinaryPOD(input, maxM_);
        readBinaryPOD(input, maxM0_);
        readBinaryPOD(input, M_);
        readBinaryPOD(input, mult_);
        readBinaryPOD(input, ef_construction_);

        validateHeader(s, max_elements_i);
        size_t max_elements = max_elements_;

        /* Structural consistency check the in-memory HierarchicalNSW::loadIndex
         * (hnswalg.h) has and this disk-persistence fork had disabled via
         * #if 0 -- reimplemented here for the three-file disk format (the
         * original block assumed per-node link-list sizes were interleaved
         * in this same file, which this format never does; links live in the
         * separate .links/.links.data sidecar files instead). Validate the
         * level0 data block the header claims actually fits in the real file,
         * with overflow-safe arithmetic, before malloc/read trust either
         * size (audit run-1, Slice 4). */
        auto pos = input.tellg();
        if (pos < 0 || total_filesize < 0 || pos > total_filesize)
            throw std::runtime_error("Index seems to be corrupted or unsupported");
        // Both operands are known non-negative above, so this fits in size_t
        // on any platform where the file itself could actually fit on disk.
        size_t remaining_bytes = static_cast<size_t>(total_filesize - pos);
        if (cur_element_count > 0 &&
            size_data_per_element_ >
                (std::numeric_limits<size_t>::max() / cur_element_count))
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (size overflow)");
        size_t level0_bytes = cur_element_count * size_data_per_element_;
        if (level0_bytes > remaining_bytes)
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported "
                "(file too small for declared element count)");
        data_level0_memory_ = (char *) malloc(max_elements * size_data_per_element_);
        if (data_level0_memory_ == nullptr)
            throw std::runtime_error("Not enough memory: loadIndex failed to allocate level0");
        input.read(data_level0_memory_, level0_bytes);
        /* The remaining_bytes check above guarantees the file *claims* to
         * have this many bytes left, but never confirms the read actually
         * delivered them (a file truncated/replaced between that check and
         * this read, still within the same TOCTOU-prone threat model, would
         * silently short-read). Without this, the unread tail of
         * data_level0_memory_ stays as uninitialized heap memory that
         * getExternalLabel() immediately trusts as a real label key a few
         * lines below, and later as real vector data in every distance
         * computation (review of audit run-1, Slice 4: PR #235). clear()
         * cannot be used for cleanup here yet (linkLists_ is not allocated
         * and element_levels_ is not sized to max_elements_ until a few
         * lines below), so free this one buffer directly. */
        if (!input) {
            free(data_level0_memory_);
            data_level0_memory_ = nullptr;
            throw std::runtime_error(
                "Index seems to be corrupted or unsupported (short read)");
        }

        allocateForLoad();

        /* By this point data_level0_memory_/linkLists_ are both allocated and
         * every linkLists_[i] for i < cur_element_count is either nullptr or
         * a valid pointer matching element_levels_[i] -- exactly clear()'s
         * own precondition, so it's already safe to use for cleanup here.
         * The try starts before the sidecar files are even opened: the
         * missing-sidecar throw a few lines below used to escape before the
         * loop's own try block began, leaking both buffers on every repeated
         * MYVECTOR_INDEX_LOAD retry against the same damaged index -- the
         * same leak-on-throw class this PR's narrower try already fixed for
         * mid-loop failures (review of audit run-1, Slice 4: PR #235). */
        try {
            std::string linksDirLocation = location + ".links";
            std::ifstream inputLinksDir(linksDirLocation, std::ios::binary);
            std::string linksDataLocation = location + ".links.data";
            std::ifstream inputLinksData(linksDataLocation, std::ios::binary);

            if (!inputLinksDir.is_open() || !inputLinksData.is_open()) {
                throw std::runtime_error("Cannot open file");
            }

            size_t current_data_pos = 0;
            std::vector<char> buf;
            while (inputLinksDir.good()) {
                unsigned int nodeID = 0,linkListSize = 0;
                readBinaryPOD(inputLinksDir, nodeID);
                readBinaryPOD(inputLinksDir, linkListSize);

                if (!inputLinksDir.good() || !linkListSize)
                  break;

                checkUpperLinks(nodeID, linkListSize);  // before sizing buf
                buf.resize(linkListSize);
                inputLinksData.read(buf.data(), linkListSize);
                /* A .links.data sidecar shorter than what .links declares would
                 * otherwise leave the tail of this buffer as uninitialized heap
                 * memory, later read as neighbor ids during ordinary graph
                 * traversal (review of audit run-1, Slice 4: PR #235). */
                if (!inputLinksData)
                    throw std::runtime_error(
                        "Index links data file seems to be corrupted "
                        "(short read)");
                setUpperLinks(nodeID, buf.data(), linkListSize);
                m_linksOffsetsInFile[nodeID] = current_data_pos;
                current_data_pos = current_data_pos + linkListSize;
            } // while
            /* The data file must end where the directory says: every list is
             * found by adding up the directory's sizes. Files written before
             * the offset fix in doCheckPoint() can hold a second copy of the
             * first node's list that no directory entry covers; the lists
             * after it were then read from the wrong place, and can still
             * look like valid neighbor lists. Such a file is longer than its
             * directory accounts for. */
            if (inputLinksData.peek() != std::ifstream::traits_type::eof())
                throw std::runtime_error(
                    "Index links data file seems to be corrupted "
                    "(more data than its directory lists)");
            inputLinksDir.close();
            inputLinksData.close();
        } catch (...) {
            clear();
            throw;
        }

        finishLoad();
        /* Searches and inserts follow neighbor ids without checking them, so
         * a graph with a bad neighbor list is refused here (the caller frees
         * it) instead of served. The length check above catches the files the
         * offset bug damaged; this catches lists that are wrong in themselves. */
        try {
            validateAdjacency();
        } catch (...) {
            clear();
            throw;
        }

        input.close();

        return;
    }


