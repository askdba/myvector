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
-- myvector_install_component.sql - MyVector Component registration script.
--
-- Component analogue of sql/myvectorplugin.sql. Installing the component
-- (INSTALL COMPONENT) auto-registers the core UDFs (myvector_construct,
-- myvector_display, myvector_distance, myvector_ann_set,
-- myvector_construct_binaryvector, myvector_hamming_distance). This script
-- adds the pieces the component framework does NOT create:
--   * the supplemental SONAME UDFs (myvector_row_distance, myvector_is_valid,
--     myvector_search_open_udf) that index build / ANN queries rely on, and
--   * the MYVECTOR_INDEX_* stored procedures and myvector_columns view.
-- Without these, a component-only install can run basic UDFs but fails the
-- HNSW index-build and ANN workflows.
--
-- Run as 'root'; all objects are registered in the "mysql" database.
--
-- Clean teardown: sql/myvector_uninstall_component.sql (UNINSTALL COMPONENT
-- does NOT drop the supplemental SONAME UDFs, so they must be dropped
-- explicitly to avoid dangling mysql.func rows).
--
-- NOTE: index build/refresh also needs a "myvector.cnf" (myvector_host /
-- myvector_user_id / myvector_user_password / myvector_port) in mysqld's CWD
-- so the build thread can connect back over TCP, and myvector_index_dir set to
-- a writable path. Those are runtime/deployment settings, not SQL objects; see
-- docs/DOCKER_IMAGES.md and scripts/smoke-component.sh.

USE mysql;

-- Create the myvector_columns view BEFORE installing the component. The
-- component's binlog thread runs OpenAllOnlineVectorIndexes() on its first
-- connection (src/component_src/myvector_binlog_service.cc), which queries
-- mysql.myvector_columns. Installing the component first opens a race where
-- that thread can query the view before it exists and skip registering
-- existing online=Y indexes. The view depends only on INFORMATION_SCHEMA, not
-- on the component, so it is safe to create first.
DROP VIEW IF EXISTS myvector_columns;

CREATE VIEW myvector_columns
AS
SELECT TABLE_SCHEMA as db, TABLE_NAME as tbl, COLUMN_NAME as col,
       COLUMN_COMMENT as info
FROM INFORMATION_SCHEMA.COLUMNS
WHERE COLUMN_COMMENT LIKE 'MYVECTOR%'
ORDER BY db,tbl,col;

-- InnoDB storage for indexes declared with storage=innodb (RFC-005,
-- docs/RFC-005-INNODB-INDEX-STORAGE.md section 4.2). Each server keeps its own
-- rows (standalone mode), so these statements and every write the component
-- makes to them stay out of the binlog. IF NOT EXISTS: re-running this script
-- keeps existing indexes. The uninstall script leaves the schema in place.
SET @myvector_old_sql_log_bin = @@SESSION.sql_log_bin;
SET SESSION sql_log_bin = 0;

CREATE DATABASE IF NOT EXISTS myvector;

CREATE TABLE IF NOT EXISTS myvector.index_meta (
  index_id        BIGINT UNSIGNED   NOT NULL AUTO_INCREMENT,
  index_name      VARBINARY(776)    NOT NULL COMMENT 'db.table.column, exact bytes',
  name_sha256     BINARY(32)        NOT NULL COMMENT 'SHA2(index_name, 256)',
  state           ENUM('active','dropped','migrating_from_file','migrating_to_file')
                                    NOT NULL,
  format_version  SMALLINT UNSIGNED NOT NULL,
  generation      BIGINT UNSIGNED   NOT NULL COMMENT 'never reset',
  ckpt_seq        BIGINT UNSIGNED   NOT NULL,
  ckpt_chunks     INT UNSIGNED      NOT NULL,
  header          VARBINARY(256)    NOT NULL,
  header_crc32    INT UNSIGNED      NOT NULL,
  metric          VARCHAR(16)       NOT NULL,
  dim             INT UNSIGNED      NOT NULL,
  vec_chunk_nodes INT UNSIGNED      NOT NULL,
  lnk_chunk_nodes INT UNSIGNED      NOT NULL,
  ckpt_gtids      MEDIUMTEXT        NOT NULL,
  writer_uuid     CHAR(36)          NOT NULL,
  ckpt_time       DATETIME(6)       NOT NULL,
  node_count      BIGINT UNSIGNED   NOT NULL,
  update_ts       BIGINT UNSIGNED   NOT NULL COMMENT 'refresh watermark (track=)',
  PRIMARY KEY (index_id),
  UNIQUE KEY (name_sha256)
) ENGINE=InnoDB ROW_FORMAT=DYNAMIC;

CREATE TABLE IF NOT EXISTS myvector.index_vectors (
  index_id    BIGINT UNSIGNED NOT NULL,
  generation  BIGINT UNSIGNED NOT NULL,
  chunk_id    INT UNSIGNED    NOT NULL,
  version     BIGINT UNSIGNED NOT NULL,
  data        LONGBLOB        NOT NULL COMMENT '(vector | label) per node',
  crc32       INT UNSIGNED    NOT NULL,
  PRIMARY KEY (index_id, generation, chunk_id, version)
) ENGINE=InnoDB ROW_FORMAT=DYNAMIC;

CREATE TABLE IF NOT EXISTS myvector.index_links (
  index_id    BIGINT UNSIGNED NOT NULL,
  generation  BIGINT UNSIGNED NOT NULL,
  chunk_id    INT UNSIGNED    NOT NULL,
  version     BIGINT UNSIGNED NOT NULL,
  level0      LONGBLOB        NOT NULL COMMENT 'level-0 links per node',
  crc32       INT UNSIGNED    NOT NULL,
  PRIMARY KEY (index_id, generation, chunk_id, version)
) ENGINE=InnoDB ROW_FORMAT=DYNAMIC;

CREATE TABLE IF NOT EXISTS myvector.index_upper (
  index_id    BIGINT UNSIGNED NOT NULL,
  generation  BIGINT UNSIGNED NOT NULL,
  node_id     INT UNSIGNED    NOT NULL,
  version     BIGINT UNSIGNED NOT NULL,
  links       LONGBLOB        NOT NULL COMMENT 'links of levels 1..L',
  crc32       INT UNSIGNED    NOT NULL,
  PRIMARY KEY (index_id, generation, node_id, version)
) ENGINE=InnoDB ROW_FORMAT=DYNAMIC;

-- The component reads and writes these tables in its own sessions as this
-- locked account: nobody can log in as it, and the myvector.cnf credentials
-- gain nothing. SESSION_VARIABLES_ADMIN lets it set sql_log_bin = 0 (and, with
-- myvector_index_replication = ON, binlog_row_image for its own sessions).
-- SELECT on performance_schema is for replicated mode (RFC-005 4.10): whether
-- this server is a replica, and whether its applier keeps the commit order
-- and filters nothing of the myvector schema.
DROP USER IF EXISTS 'mysql.myvector'@'localhost';
CREATE USER 'mysql.myvector'@'localhost' ACCOUNT LOCK;
GRANT SELECT, INSERT, UPDATE, DELETE ON myvector.* TO 'mysql.myvector'@'localhost';
GRANT SELECT ON performance_schema.* TO 'mysql.myvector'@'localhost';
GRANT SESSION_VARIABLES_ADMIN ON *.* TO 'mysql.myvector'@'localhost';

SET SESSION sql_log_bin = @myvector_old_sql_log_bin;

-- sqlfluff: disable=PRS
INSTALL COMPONENT 'file://myvector';
-- sqlfluff: enable=PRS

-- Supplemental UDFs. These are defined in myvector.so but are NOT registered
-- by the component's own register_udfs(), so create them explicitly by SONAME.
DROP FUNCTION IF EXISTS myvector_row_distance;
DROP FUNCTION IF EXISTS myvector_is_valid;
DROP FUNCTION IF EXISTS myvector_search_open_udf;

-- myvector_row_distance(pkid INT)
-- Return : Distance of the selected approximate near neighbour to the query vector.
-- Used in the SELECT list when a MYVECTOR_IS_ANN query is run.
CREATE FUNCTION myvector_row_distance  RETURNS REAL     SONAME 'myvector.so';

-- myvector_is_valid(vec1 VARBINARY, INT dim)
-- Return : 1 if vector is valid w.r.t. dimension & checksum, 0 otherwise.
-- Critical to detect vector column tampering or malformed vectors.
CREATE FUNCTION myvector_is_valid      RETURNS INTEGER  SONAME 'myvector.so';

-- myvector_search_open_udf() - internal function, not for direct use.
-- It requires MYVECTOR_ADMIN or SUPER of the account it runs as (#387). The
-- MYVECTOR_INDEX_* procedures below that are SQL SECURITY DEFINER (the
-- default) run as the account that runs this script, so EXECUTE on one of
-- them is what lets another account use it.
CREATE FUNCTION myvector_search_open_udf RETURNS STRING SONAME 'myvector.so';

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_BUILD;

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_REFRESH;

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_DROP;

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_LOAD;

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_STATUS;

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_INTERNAL;

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_MIGRATE;

DROP PROCEDURE IF EXISTS MYVECTOR_ANN_FILTERED;

DROP PROCEDURE IF EXISTS MYVECTOR_BINLOG_STOP;

DROP PROCEDURE IF EXISTS MYVECTOR_INDEX_TAKEOVER;

DROP PROCEDURE IF EXISTS MYVECTOR_UNINSTALL_CHECK;

DROP PROCEDURE IF EXISTS MYVECTOR_PREPARE_UNINSTALL;

DELIMITER //


CREATE PROCEDURE MYVECTOR_INDEX_STATUS(
	IN myvectorcolumn VARCHAR(256))
BEGIN
        DECLARE extra   VARCHAR(1024);
        DECLARE pkid    VARCHAR(1024);

        SET extra = '';
        SET pkid  = '';

        CALL MYVECTOR_INDEX_INTERNAL(myvectorcolumn, pkid, 'status', extra);

END
//

CREATE PROCEDURE MYVECTOR_INDEX_DROP(
	IN myvectorcolumn VARCHAR(256))
BEGIN
        DECLARE extra   VARCHAR(1024);
        DECLARE pkid    VARCHAR(1024);

        SET extra = '';
        SET pkid  = '';

        CALL MYVECTOR_INDEX_INTERNAL(myvectorcolumn, pkid, 'drop', extra);
END
//

CREATE PROCEDURE MYVECTOR_INDEX_LOAD(
	IN myvectorcolumn VARCHAR(256))
BEGIN
        DECLARE extra   VARCHAR(1024);
        DECLARE pkid    VARCHAR(1024);

        SET extra = '';
        SET pkid  = '';

        CALL MYVECTOR_INDEX_INTERNAL(myvectorcolumn, pkid, 'load', extra);
END
//

CREATE PROCEDURE MYVECTOR_INDEX_REFRESH(
	IN myvectorcolumn VARCHAR(256),
	IN pkidcolumn     VARCHAR(64))
BEGIN
        DECLARE extra   VARCHAR(1024);

        SET extra = '';

        CALL MYVECTOR_INDEX_INTERNAL(myvectorcolumn, pkidcolumn, 'refresh', extra);
END
//

CREATE PROCEDURE MYVECTOR_INDEX_INTERNAL(
	IN myvectorcolumn VARCHAR(256),
	IN pkidcolumn     VARCHAR(64),
	IN action         VARCHAR(64),
        IN extra          VARCHAR(1024))
BEGIN
	DECLARE pos INT;
	DECLARE status  VARCHAR(1024);
	DECLARE temp    VARCHAR(256);
	DECLARE dbname  VARCHAR(64);
	DECLARE tname   VARCHAR(64);
	DECLARE cname   VARCHAR(64);
	DECLARE colinfo VARCHAR(1024);
	DECLARE CONTINUE HANDLER FOR NOT FOUND SET colinfo = NULL;
	-- Verify column name is db.table.column

        -- Read column comment from I_S.COLUMNS
        SET pos    = LOCATE('.', myvectorcolumn);
	SET dbname = SUBSTR(myvectorcolumn, 1, pos-1);
	SET temp   = SUBSTR(myvectorcolumn, pos+1);
	SET pos    = LOCATE('.', temp);
	SET tname  = SUBSTR(temp, 1, pos-1);
	SET cname  = SUBSTR(temp, pos+1);


	SELECT column_comment INTO colinfo FROM INFORMATION_SCHEMA.COLUMNS
	WHERE table_schema = dbname AND table_name = tname AND
	column_name = cname;

	IF colinfo IS NULL THEN
	  SELECT myvectorcolumn AS InputVectorColumnName, CONCAT(dbname,'.',tname,'.',cname) AS ParsedVectorColumnName;
          SELECT 'Please use the fully qualified vector column name : <database>.<table>.<column>' AS Message;
	  SIGNAL SQLSTATE '50001' SET MESSAGE_TEXT = 'Vector column not found. Please use the fully qualified name: <database>.<table>.<column>.';
        END IF;

	-- SELECT CONCAT('Column Comment is :',colinfo);

	IF NOT REGEXP_LIKE(colinfo, '^[[:space:]]*MYVECTOR COLUMN', 'i') THEN
	  SIGNAL SQLSTATE '50002' SET MESSAGE_TEXT = 'The specified column is not a MYVECTOR column.';
	END IF;

	IF action = "refresh" AND LOCATE("track=", colinfo) = 0 THEN
	  SIGNAL SQLSTATE '50003' SET MESSAGE_TEXT = 'MyVector tracking timestamp column not found for incremental refresh.';
	END IF;

        -- Call UDF to open/build/load index
        SET status  = MYVECTOR_SEARCH_OPEN_UDF(myvectorcolumn, colinfo, pkidcolumn, action, extra);

        -- below output goes to the terminal as a single status from this procedure
        SELECT status As Status;

        -- RFC-005 4.8: an index stored in InnoDB without replicated mode while
        -- replicas are connected. A warning on the CALL (SHOW WARNINGS), last,
        -- so that no later statement clears it; Status stays as it is.
        -- #380: so is an online=Y index built or loaded while the binlog
        -- listener is off (nothing applies row changes to it). That one comes
        -- first: a SIGNAL carries 128 characters, and a second SIGNAL would
        -- replace the first. The error log has both.
        IF (action = 'build' OR action = 'load') AND LEFT(status, 7) = 'SUCCESS' THEN
          SET extra = IFNULL(MYVECTOR_SEARCH_OPEN_UDF(myvectorcolumn, colinfo, '', 'online_warning', ''), '');
          -- Asked for every build, also when the online warning is the one
          -- shown: the function writes its warning to the error log.
          IF action = 'build' THEN
            SET temp = IFNULL(MYVECTOR_SEARCH_OPEN_UDF(myvectorcolumn, colinfo, '', 'replica_warning', ''), '');
            IF extra = '' THEN
              SET extra = temp;
            END IF;
          END IF;
          SET extra = LEFT(extra, 128);
          IF extra <> '' THEN
            SIGNAL SQLSTATE '01000' SET MESSAGE_TEXT = extra, MYSQL_ERRNO = 1642;
          END IF;
        END IF;

END
//

-- MYVECTOR_INDEX_MIGRATE - move an HNSW index between files ('file') and
-- InnoDB tables ('innodb') without rebuilding it (RFC-005 section 4.11).
--
-- Three steps, each skipped if it is already done, so calling the procedure
-- again after an error or a crash continues where it stopped:
--   1. the component saves the index to the target storage and uses it;
--   2. ALTER TABLE changes storage= in the column comment;
--   3. the component removes the copy on the old storage.
--
-- With myvector_index_replication = ON only 'innodb' is available, and only
-- on the server that writes the index rows (the primary): the rows and the
-- ALTER TABLE replicate, and each replica switches from its own files to the
-- primary's index when the move is complete.
--
-- SQL SECURITY INVOKER: the ALTER TABLE runs with the caller's privileges and
-- metadata locks. It restates the column from INFORMATION_SCHEMA (type,
-- nullability, visibility). A column with more than that (a default, a
-- generation expression, a character set) is refused before anything is
-- changed: change storage= in its comment with your own ALTER TABLE, then call
-- this procedure again, which then does steps 1 and 3.
CREATE PROCEDURE MYVECTOR_INDEX_MIGRATE(
	IN myvectorcolumn VARCHAR(256),
	IN target         VARCHAR(16))
SQL SECURITY INVOKER
BEGIN
	DECLARE pos INT;
	DECLARE status   VARCHAR(1024);
	DECLARE temp     VARCHAR(256);
	DECLARE dbname   VARCHAR(64);
	DECLARE tname    VARCHAR(64);
	DECLARE cname    VARCHAR(64);
	DECLARE colinfo  VARCHAR(1024);
	DECLARE ctype    TEXT;
	DECLARE cnull    VARCHAR(3);
	DECLARE cdefault TEXT;
	DECLARE cextra   VARCHAR(256);
	DECLARE cgen     TEXT;
	DECLARE ccharset VARCHAR(64);
	DECLARE cur      VARCHAR(64);
	DECLARE newinfo  VARCHAR(1100);
	DECLARE lit      VARCHAR(2300);
	DECLARE prefix   VARCHAR(1024);
	DECLARE opts     VARCHAR(1024);
	DECLARE colinfo2 VARCHAR(1024);
	DECLARE ctype2   TEXT;
	DECLARE cnull2   VARCHAR(3);
	DECLARE cdefault2 TEXT;
	DECLARE cextra2  VARCHAR(256);
	DECLARE cgen2    TEXT;
	DECLARE ccharset2 VARCHAR(64);
	DECLARE keyre    VARCHAR(128)
	    DEFAULT '(^|[,|[:space:]])storage[[:space:]]*=[[:space:]]*[[:alnum:]_]+';
	DECLARE CONTINUE HANDLER FOR NOT FOUND SET colinfo = NULL;

	SET pos    = LOCATE('.', myvectorcolumn);
	SET dbname = SUBSTR(myvectorcolumn, 1, pos-1);
	SET temp   = SUBSTR(myvectorcolumn, pos+1);
	SET pos    = LOCATE('.', temp);
	SET tname  = SUBSTR(temp, 1, pos-1);
	SET cname  = SUBSTR(temp, pos+1);
	SET target = LOWER(TRIM(target));

	IF target IS NULL OR target NOT IN ('innodb', 'file') THEN
	  SIGNAL SQLSTATE '50004' SET MESSAGE_TEXT = 'The target storage must be ''innodb'' or ''file''.';
	END IF;

	SELECT column_comment, column_type, is_nullable, column_default, extra,
	       generation_expression, character_set_name
	INTO colinfo, ctype, cnull, cdefault, cextra, cgen, ccharset
	FROM INFORMATION_SCHEMA.COLUMNS
	WHERE table_schema = dbname AND table_name = tname AND column_name = cname;

	IF colinfo IS NULL THEN
	  SIGNAL SQLSTATE '50001' SET MESSAGE_TEXT = 'Vector column not found. Please use the fully qualified name: <database>.<table>.<column>.';
	END IF;
	IF NOT REGEXP_LIKE(colinfo, '^[[:space:]]*MYVECTOR COLUMN', 'i') THEN
	  SIGNAL SQLSTATE '50002' SET MESSAGE_TEXT = 'The specified column is not a MYVECTOR column.';
	END IF;

	-- As the component reads a comment: with a '|' the options are what
	-- follows the first one, and the text before it is free.
	SET pos    = LOCATE('|', colinfo);
	SET prefix = LEFT(colinfo, pos);
	SET opts   = SUBSTR(colinfo, pos + 1);
	SET cur = REGEXP_SUBSTR(opts, keyre, 1, 1, 'c');
	SET cur = IF(cur IS NULL, 'file', LOWER(TRIM(SUBSTRING_INDEX(cur, '=', -1))));

	IF cur <> target AND
	   (cdefault IS NOT NULL OR IFNULL(cgen, '') <> '' OR ccharset IS NOT NULL OR
	    UPPER(IFNULL(cextra, '')) NOT IN ('', 'INVISIBLE')) THEN
	  SIGNAL SQLSTATE '50005' SET MESSAGE_TEXT = 'MYVECTOR_INDEX_MIGRATE cannot restate this column; change storage= in its comment with ALTER TABLE, then call it again.';
	END IF;

	-- The new comment is made, and found to fit, before anything is moved.
	IF cur <> target THEN
	  IF REGEXP_LIKE(opts, keyre, 'c') THEN
	    SET newinfo = CONCAT(prefix,
	      REGEXP_REPLACE(opts, keyre, CONCAT('$1storage=', target), 1, 1, 'c'));
	  ELSE
	    SET newinfo = CONCAT(prefix, RTRIM(opts), ',storage=', target);
	  END IF;
	  IF CHAR_LENGTH(newinfo) > 1024 THEN
	    SIGNAL SQLSTATE '50006' SET MESSAGE_TEXT = 'The column comment would be longer than 1024 characters with storage= added.';
	  END IF;
	END IF;

	SET status = MYVECTOR_SEARCH_OPEN_UDF(myvectorcolumn, colinfo, '', 'migrate', target);

	IF status = 'SUCCESS' AND cur <> target THEN
	  -- Step 1 can take a while: restate the column only as it was read.
	  SELECT column_comment, column_type, is_nullable, column_default, extra,
	         generation_expression, character_set_name
	  INTO colinfo2, ctype2, cnull2, cdefault2, cextra2, cgen2, ccharset2
	  FROM INFORMATION_SCHEMA.COLUMNS
	  WHERE table_schema = dbname AND table_name = tname AND column_name = cname;
	  IF colinfo IS NULL OR NOT (colinfo2 <=> colinfo AND ctype2 <=> ctype AND
	      cnull2 <=> cnull AND cdefault2 <=> cdefault AND cextra2 <=> cextra AND
	      cgen2 <=> cgen AND ccharset2 <=> ccharset) THEN
	    SIGNAL SQLSTATE '50007' SET MESSAGE_TEXT = 'The column definition changed while the index was being moved; call MYVECTOR_INDEX_MIGRATE again.';
	  END IF;
	  -- A string literal for the statement text, in the SQL mode this
	  -- procedure runs (and parses the statement) in.
	  SET lit = REPLACE(newinfo, '''', '''''');
	  IF FIND_IN_SET('NO_BACKSLASH_ESCAPES', @@sql_mode) = 0 THEN
	    SET lit = REPLACE(lit, CHAR(92 USING utf8mb4),
	                      CONCAT(CHAR(92 USING utf8mb4), CHAR(92 USING utf8mb4)));
	  END IF;
	  SET @myvector_migrate_sql = CONCAT(
	    'ALTER TABLE `', REPLACE(dbname, '`', '``'), '`.`', REPLACE(tname, '`', '``'),
	    '` MODIFY COLUMN `', REPLACE(cname, '`', '``'), '` ', ctype,
	    IF(cnull = 'NO', ' NOT NULL', ' NULL'),
	    IF(UPPER(IFNULL(cextra, '')) = 'INVISIBLE', ' INVISIBLE', ''),
	    ' COMMENT ''', lit, '''');
	  PREPARE myvector_migrate_stmt FROM @myvector_migrate_sql;
	  BEGIN
	    DECLARE EXIT HANDLER FOR SQLEXCEPTION
	    BEGIN
	      DEALLOCATE PREPARE myvector_migrate_stmt;
	      SET @myvector_migrate_sql = NULL;
	      RESIGNAL;
	    END;
	    EXECUTE myvector_migrate_stmt;
	  END;
	  DEALLOCATE PREPARE myvector_migrate_stmt;
	  SET @myvector_migrate_sql = NULL;
	  SET colinfo = newinfo;
	END IF;

	IF status = 'SUCCESS' THEN
	  SET status = MYVECTOR_SEARCH_OPEN_UDF(myvectorcolumn, colinfo, '', 'migrate_finish', target);
	END IF;

	SELECT status AS Status;

	-- RFC-005 4.8, as after a build (see MYVECTOR_INDEX_INTERNAL).
	IF status = 'SUCCESS' AND target = 'innodb' THEN
	  SET status = IFNULL(MYVECTOR_SEARCH_OPEN_UDF(myvectorcolumn, colinfo, '', 'replica_warning', ''), '');
	  IF status <> '' THEN
	    SIGNAL SQLSTATE '01000' SET MESSAGE_TEXT = status, MYSQL_ERRNO = 1642;
	  END IF;
	END IF;
END
//

-- action is 'build', 'refresh', 'load', 'drop'
CREATE PROCEDURE MYVECTOR_INDEX_BUILD(
	IN myvectorcolumn VARCHAR(256),
	IN pkidcolumn     VARCHAR(64))
BEGIN
        DECLARE extra   VARCHAR(1024);
        SET extra = '';

        CALL MYVECTOR_INDEX_INTERNAL(myvectorcolumn, pkidcolumn, 'build', extra);

END
//

-- MYVECTOR_ANN_FILTERED - the k rows nearest to searchvec among the rows that
-- pass predicate, for filters that match many rows. Returns a result set of
-- (<pkidcolumn>, distance), nearest first.
--
-- It fetches the nearest candidates from the index ('nn=<fetch>'), keeps the
-- ones that pass the predicate and, if fewer than k pass, fetches more and
-- retries. When 10000 candidates (the most myvector_ann_set returns), or all
-- the index returns, still hold fewer than k matches, it falls back to a search
-- restricted to the matching keys (SELECT JSON_ARRAYAGG(...) WHERE predicate).
-- So it returns k rows whenever at least k indexed rows match.
--
-- predicate is SQL text, like a view's WHERE clause. It runs with the
-- privileges of the caller (SQL SECURITY INVOKER), never of the definer.
CREATE PROCEDURE MYVECTOR_ANN_FILTERED(
	IN myvectorcolumn VARCHAR(256),
	IN pkidcolumn     VARCHAR(64),
	IN searchvec      LONGBLOB,
	IN k              INT,
	IN predicate      LONGTEXT)
SQL SECURITY INVOKER
BEGIN
	DECLARE pos      INT;
	DECLARE temp     VARCHAR(256);
	DECLARE dbname   VARCHAR(64);
	DECLARE tname    VARCHAR(64);
	DECLARE cname    VARCHAR(64);
	DECLARE colinfo  VARCHAR(1024);
	DECLARE idfound  INT;
	DECLARE tbl      VARCHAR(300);
	DECLARE idq      VARCHAR(200);
	DECLARE annargs  LONGTEXT;
	DECLARE pred     LONGTEXT;
	DECLARE fetchn   INT;
	DECLARE maxfetch INT DEFAULT 10000;  -- MYVECTOR_MAX_ANN_RETURN_COUNT
	DECLARE ncand    INT;
	DECLARE nmatch   INT;
	DECLARE fallback INT DEFAULT 0;
	DECLARE done     INT DEFAULT 0;
	DECLARE CONTINUE HANDLER FOR NOT FOUND SET colinfo = NULL;

	IF k IS NULL OR k < 1 OR k > maxfetch THEN
	  SIGNAL SQLSTATE '50004' SET MESSAGE_TEXT = 'MYVECTOR_ANN_FILTERED: k must be between 1 and 10000.';
	END IF;
	IF searchvec IS NULL THEN
	  SIGNAL SQLSTATE '50005' SET MESSAGE_TEXT = 'MYVECTOR_ANN_FILTERED: the search vector is NULL.';
	END IF;

	SET pos    = LOCATE('.', myvectorcolumn);
	SET dbname = SUBSTR(myvectorcolumn, 1, pos-1);
	SET temp   = SUBSTR(myvectorcolumn, pos+1);
	SET pos    = LOCATE('.', temp);
	SET tname  = SUBSTR(temp, 1, pos-1);
	SET cname  = SUBSTR(temp, pos+1);

	SELECT column_comment INTO colinfo FROM INFORMATION_SCHEMA.COLUMNS
	WHERE table_schema = dbname AND table_name = tname AND column_name = cname;
	IF colinfo IS NULL THEN
	  SIGNAL SQLSTATE '50001' SET MESSAGE_TEXT = 'Vector column not found. Please use the fully qualified name: <database>.<table>.<column>.';
	END IF;
	IF NOT REGEXP_LIKE(colinfo, '^[[:space:]]*MYVECTOR COLUMN', 'i') THEN
	  SIGNAL SQLSTATE '50002' SET MESSAGE_TEXT = 'The specified column is not a MYVECTOR column.';
	END IF;
	SELECT COUNT(*) INTO idfound FROM INFORMATION_SCHEMA.COLUMNS
	WHERE table_schema = dbname AND table_name = tname AND column_name = pkidcolumn;
	IF idfound = 0 THEN
	  SIGNAL SQLSTATE '50006' SET MESSAGE_TEXT = 'MYVECTOR_ANN_FILTERED: key column not found in the table.';
	END IF;

	-- Names are quoted as identifiers or string literals, and the vector is
	-- passed as a hex literal. Only the predicate is inserted as SQL; it gets
	-- its own lines so a trailing "-- comment" cannot swallow the rest.
	SET tbl     = CONCAT('`', REPLACE(dbname, '`', '``'), '`.`',
	                     REPLACE(tname, '`', '``'), '`');
	SET idq     = CONCAT('`', REPLACE(pkidcolumn, '`', '``'), '`');
	SET annargs = CONCAT(QUOTE(myvectorcolumn), ', ', QUOTE(pkidcolumn),
	                     ', X''', HEX(searchvec), '''');
	SET pred    = CONCAT('(\n', IF(TRIM(IFNULL(predicate, '')) = '', 'TRUE', predicate), '\n)');
	SET fetchn  = LEAST(maxfetch, GREATEST(100, k * 10));

	WHILE done = 0 DO
	  SET @_myvector_sql = CONCAT('SELECT myvector_ann_set(', annargs,
	      ', ''nn=', fetchn, ''') INTO @_myvector_js');
	  PREPARE _myvector_stmt FROM @_myvector_sql;
	  EXECUTE _myvector_stmt;
	  DEALLOCATE PREPARE _myvector_stmt;
	  SET ncand = IFNULL(JSON_LENGTH(@_myvector_js), 0);

	  SET @_myvector_sql = CONCAT('SELECT COUNT(*) INTO @_myvector_n FROM ', tbl,
	      ' WHERE ', idq, ' IN (SELECT `myvecid` FROM JSON_TABLE(@_myvector_js,',
	      ' ''$[*]'' COLUMNS(`myvecid` BIGINT PATH ''$'')) `_mvann`) AND ', pred);
	  PREPARE _myvector_stmt FROM @_myvector_sql;
	  EXECUTE _myvector_stmt;
	  DEALLOCATE PREPARE _myvector_stmt;
	  SET nmatch = @_myvector_n;

	  IF nmatch >= k THEN
	    SET done = 1;
	  ELSEIF ncand < fetchn OR fetchn >= maxfetch THEN
	    -- The index returned all it has, or the filter is too selective for
	    -- 10000 candidates: search just the matching keys instead.
	    SET done = 1;
	    SET fallback = 1;
	  ELSEIF nmatch = 0 THEN
	    SET fetchn = LEAST(maxfetch, fetchn * 4);
	  ELSE                         -- aim for 1.5x the matches needed
	    SET fetchn = LEAST(maxfetch,
	        GREATEST(fetchn * 2, CEIL(fetchn * k * 1.5 / nmatch)));
	  END IF;
	END WHILE;

	-- Search again inside the final statement, so that myvector_row_distance()
	-- sees the distances of this search.
	IF fallback = 1 THEN
	  SET annargs = CONCAT(annargs, ', ''nn=', k, ''', (SELECT JSON_ARRAYAGG(',
	      idq, ') FROM ', tbl, ' WHERE ', pred, ')');
	ELSE
	  SET annargs = CONCAT(annargs, ', ''nn=', fetchn, '''');
	END IF;
	SET @_myvector_sql = CONCAT('SELECT ', idq, ', myvector_row_distance(', idq,
	    ') AS `distance` FROM ', tbl, ' WHERE ', idq,
	    ' IN (SELECT `myvecid` FROM (SELECT myvector_ann_set(', annargs,
	    ') `_mvjson`) `_mvsrc`, JSON_TABLE(`_mvsrc`.`_mvjson`, ''$[*]''',
	    ' COLUMNS(`myvecid` BIGINT PATH ''$'')) `_mvann`) AND ', pred,
	    ' ORDER BY `distance`, ', idq, ' LIMIT ', k);
	PREPARE _myvector_stmt FROM @_myvector_sql;
	EXECUTE _myvector_stmt;
	DEALLOCATE PREPARE _myvector_stmt;

	SET @_myvector_sql = NULL;
	SET @_myvector_js  = NULL;
	SET @_myvector_n   = NULL;
END
//


-- MYVECTOR_BINLOG_STOP() - stop the binlog listener of online=Y indexes and wait
-- until the server has ended its binlog sessions. Run it in the session that then
-- runs UNINSTALL COMPONENT: while those sessions exist, UNINSTALL COMPONENT fails
-- with ERROR 3540 (#189). Online updates stay off until the component is installed
-- again (or the server restarts).
CREATE PROCEDURE MYVECTOR_BINLOG_STOP()
BEGIN
	DECLARE ids    VARCHAR(2048);
	DECLARE rest   VARCHAR(2048);
	DECLARE one_id BIGINT UNSIGNED;
	DECLARE n_left INT DEFAULT 0;
	DECLARE tries  INT DEFAULT 0;
	DECLARE msg    VARCHAR(255);
	-- The session may already have ended (1094), or the caller may lack
	-- CONNECTION_ADMIN (1095): it then ends on its own within about a second.
	DECLARE CONTINUE HANDLER FOR 1094, 1095 BEGIN END;

	SET ids  = myvector_binlog_stop();
	SET rest = ids;
	WHILE rest <> '' DO
		SET one_id = CAST(SUBSTRING_INDEX(rest, ',', 1) AS UNSIGNED);
		SET rest   = IF(LOCATE(',', rest) > 0, SUBSTRING(rest, LOCATE(',', rest) + 1), '');
		IF EXISTS (SELECT 1 FROM INFORMATION_SCHEMA.PROCESSLIST WHERE ID = one_id) THEN
			KILL CONNECTION one_id;
		END IF;
	END WHILE;

	waitloop: LOOP
		SELECT COUNT(*) INTO n_left FROM INFORMATION_SCHEMA.PROCESSLIST
		WHERE ids <> '' AND FIND_IN_SET(ID, ids);
		IF n_left = 0 OR tries >= 100 THEN
			LEAVE waitloop;
		END IF;
		DO SLEEP(0.1);
		SET tries = tries + 1;
	END LOOP;

	IF n_left > 0 THEN
		-- An error, so a script stops here: UNINSTALL COMPONENT would fail with
		-- ERROR 3540, after the uninstall script had dropped the procedures.
		SET msg = LEFT(CONCAT('MYVECTOR_BINLOG_STOP: binlog sessions still open after 10s: ', ids), 255);
		SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = msg;
	END IF;
	SELECT 'SUCCESS: binlog listener stopped' AS Status;
END
//


-- MYVECTOR_INDEX_TAKEOVER() - replicated mode (myvector_index_replication = ON):
-- make this server the writer of every storage=innodb index. Run it on the new
-- primary after a failover (after STOP REPLICA; RESET REPLICA ALL; and with
-- read_only off), or on a server restored or cloned from the primary. STOP THE OLD
-- PRIMARY OR MAKE IT READ-ONLY FIRST: two servers that both write the index rows
-- cannot be told apart from inside the database. Lists every index: resumed from
-- its last checkpoint, or in need of MYVECTOR_INDEX_BUILD. Needs
-- REPLICATION_SLAVE_ADMIN.
--
-- SQL SECURITY INVOKER: the privilege check is of the caller, not of the
-- account that installed MyVector.
CREATE PROCEDURE MYVECTOR_INDEX_TAKEOVER()
SQL SECURITY INVOKER
BEGIN
	DECLARE res LONGTEXT;
	DECLARE msg VARCHAR(128);
	SET res = CONVERT(myvector_index_takeover() USING utf8mb4);
	IF res IS NULL OR NOT JSON_VALID(res) THEN
		SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'MYVECTOR_INDEX_TAKEOVER: no result (see the server log)';
	END IF;
	IF JSON_LENGTH(res) = 1 AND JSON_UNQUOTE(JSON_EXTRACT(res, '$[0]')) LIKE 'ERROR: %' THEN
		SET msg = LEFT(CONCAT('MYVECTOR_INDEX_TAKEOVER: ', SUBSTRING(JSON_UNQUOTE(JSON_EXTRACT(res, '$[0]')), 8)), 128);
		SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = msg;
	END IF;
	SELECT t.line AS Status FROM JSON_TABLE(res, '$[*]' COLUMNS (line TEXT PATH '$')) AS t;
END
//


-- MYVECTOR_UNINSTALL_CHECK() - list the other sessions that can make UNINSTALL
-- COMPONENT fail with ERROR 3540 (#155). Every server session that has run a
-- query since the component was installed holds a reference to its
-- event_tracking_parse service until the session ends, and MySQL refuses to
-- unload a component whose services are still referenced. MySQL does not show
-- which sessions have run a query, so every other client session is listed.
-- Read-only.
CREATE PROCEDURE MYVECTOR_UNINSTALL_CHECK()
BEGIN
	DECLARE n INT DEFAULT 0;
	SELECT COUNT(*) INTO n FROM INFORMATION_SCHEMA.PROCESSLIST
	WHERE ID <> CONNECTION_ID() AND COMMAND <> 'Daemon'
	  AND USER NOT IN ('system user', 'event_scheduler');
	IF n = 0 THEN
		SELECT 'OK: no other sessions; UNINSTALL COMPONENT can run now' AS Status;
	ELSE
		SELECT ID, USER, HOST, DB, COMMAND, TIME, STATE,
		       IF(COMMAND LIKE 'Binlog Dump%',
		          'binlog dump: the MyVector listener (MYVECTOR_BINLOG_STOP ends it) or a replica',
		          'client session: blocks UNINSTALL if it has run a query') AS Note
		FROM INFORMATION_SCHEMA.PROCESSLIST
		WHERE ID <> CONNECTION_ID() AND COMMAND <> 'Daemon'
		  AND USER NOT IN ('system user', 'event_scheduler')
		ORDER BY ID;
	END IF;
END
//


-- MYVECTOR_PREPARE_UNINSTALL(kill_others) - get ready for UNINSTALL COMPONENT in
-- this session: stop the binlog listener (MYVECTOR_BINLOG_STOP), then check for
-- other sessions that would make UNINSTALL fail with ERROR 3540 (#155).
--   kill_others = 0: only report. Raises an error naming the sessions if any
--                    remain, so a script stops before dropping anything. Client
--                    sessions are checked before the listener is stopped; only a
--                    replica's 'Binlog Dump' session is found after it.
--   kill_others = 1: KILL every other client session (including application
--                    connections and replicas) and wait up to 10 s for them to
--                    end. Clients that reconnect before UNINSTALL block it again.
CREATE PROCEDURE MYVECTOR_PREPARE_UNINSTALL(IN kill_others BOOLEAN)
BEGIN
	DECLARE ids    TEXT;
	DECLARE rest   TEXT;
	DECLARE one_id BIGINT UNSIGNED;
	DECLARE n_left INT DEFAULT 0;
	DECLARE tries  INT DEFAULT 0;
	DECLARE msg    VARCHAR(128);
	DECLARE saved_gc_len BIGINT UNSIGNED;
	-- The session may already have ended (1094), or the caller may lack
	-- CONNECTION_ADMIN for it (1095): it is then reported as remaining below.
	DECLARE CONTINUE HANDLER FOR 1094, 1095 BEGIN END;

	SET saved_gc_len = @@SESSION.group_concat_max_len;
	SET SESSION group_concat_max_len = 1048576;

	IF NOT kill_others THEN
		-- Check ordinary client sessions BEFORE stopping the listener (whose own
		-- session shows as 'Binlog Dump'), so a script that stops here leaves
		-- online updates running.
		SELECT IFNULL(GROUP_CONCAT(ID ORDER BY ID), '') INTO rest
		FROM INFORMATION_SCHEMA.PROCESSLIST
		WHERE ID <> CONNECTION_ID() AND COMMAND <> 'Daemon'
		  AND COMMAND NOT LIKE 'Binlog Dump%'
		  AND USER NOT IN ('system user', 'event_scheduler');
		IF rest <> '' THEN
			SET SESSION group_concat_max_len = saved_gc_len;
			CALL MYVECTOR_UNINSTALL_CHECK();
			SET msg = LEFT(CONCAT('Other sessions may block UNINSTALL COMPONENT (#155): ', rest,
			                      '. See MYVECTOR_UNINSTALL_CHECK()'), 128);
			SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = msg;
		END IF;
	END IF;

	CALL MYVECTOR_BINLOG_STOP();

	IF kill_others THEN
		SELECT IFNULL(GROUP_CONCAT(ID), '') INTO ids FROM INFORMATION_SCHEMA.PROCESSLIST
		WHERE ID <> CONNECTION_ID() AND COMMAND <> 'Daemon'
		  AND USER NOT IN ('system user', 'event_scheduler');
		SET rest = ids;
		WHILE rest <> '' DO
			SET one_id = CAST(SUBSTRING_INDEX(rest, ',', 1) AS UNSIGNED);
			SET rest   = IF(LOCATE(',', rest) > 0, SUBSTRING(rest, LOCATE(',', rest) + 1), '');
			IF EXISTS (SELECT 1 FROM INFORMATION_SCHEMA.PROCESSLIST WHERE ID = one_id) THEN
				KILL CONNECTION one_id;
			END IF;
		END WHILE;
		waitloop: LOOP
			SELECT COUNT(*) INTO n_left FROM INFORMATION_SCHEMA.PROCESSLIST
			WHERE ids <> '' AND FIND_IN_SET(ID, ids);
			IF n_left = 0 OR tries >= 100 THEN
				LEAVE waitloop;
			END IF;
			DO SLEEP(0.1);
			SET tries = tries + 1;
		END LOOP;
	END IF;

	-- Check again, now including binlog dumps: a replica's dump session blocks
	-- UNINSTALL too. This also catches clients that connected meanwhile.
	SELECT IFNULL(GROUP_CONCAT(ID ORDER BY ID), '') INTO rest FROM INFORMATION_SCHEMA.PROCESSLIST
	WHERE ID <> CONNECTION_ID() AND COMMAND <> 'Daemon'
	  AND USER NOT IN ('system user', 'event_scheduler');
	SET SESSION group_concat_max_len = saved_gc_len;

	IF rest <> '' THEN
		CALL MYVECTOR_UNINSTALL_CHECK();
		SET msg = LEFT(CONCAT('Other sessions may block UNINSTALL COMPONENT (#155): ', rest,
		                      '. See MYVECTOR_UNINSTALL_CHECK()'), 128);
		SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = msg;
	END IF;
	SELECT 'SUCCESS: run UNINSTALL COMPONENT now, from this session' AS Status;
END
//

DELIMITER ;
