/*
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 */

#ifndef GPOD_WAVEDB_H
#define GPOD_WAVEDB_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include <glib.h>

/* WaveformDB v2: the seek bar waveforms on the iPod, as bluewheel's firmware
 * reads them, in one file:
 *
 *   iPod_Control/Waveforms/WaveformDB
 *
 * all little-endian, three parts with nothing between them:
 *   header (32)  "mhwd", u32 header_len 32, u32 total_len, u32 version 2,
 *                u32 entry_count, u32 entry_size 16, u32 generation, u32 0
 *   index        entry_count entries of entry_size bytes, sorted by dbid,
 *                unique: u64 dbid (the iTunesDB's), u32 offset of the record
 *                from the start of the file, u16 size, u16 0
 *   records      NTWV v1 records (gpod-waveform.h), packed, in index order
 *
 * The whole file is built in memory at each write, written to WaveformDB.tmp
 * and renamed over WaveformDB, so the file on disk is always a complete old or
 * new database; generation goes up by one at each write.  A WaveformDB of
 * another version (v1) or one that can't be read counts as empty, and v1's
 * W*.wvd data files are deleted at the next write.  Not thread safe: callers
 * serialise.
 */

#define GPOD_WAVEDB_DIR          "iPod_Control/Waveforms"
#define GPOD_WAVEDB_FILE         "WaveformDB"
#define GPOD_WAVEDB_VERSION      2
#define GPOD_WAVEDB_HEADER_LEN   32
#define GPOD_WAVEDB_ENTRY_SIZE   16
#define GPOD_WAVEDB_MAX_ENTRIES  65535
#define GPOD_WAVEDB_MAX_BARS     512

struct gpod_wavedb_entry {
    uint64_t  dbid;
    uint32_t  offset;  // of its record in the file last read or written, 0 for one not written yet
    uint16_t  size;    // of its record: 12 + bars
};

struct gpod_wavedb;

/* The database of the iPod at mountpoint_; empty when there is none, or it is
 * another version or can't be read (*warn_, if given, then says why: g_free
 * it).  Never NULL.
 */
struct gpod_wavedb*  gpod_wavedb_open(const char* mountpoint_, char** warn_);
void  gpod_wavedb_close(struct gpod_wavedb* db_);

// the iPod already has a Waveforms directory (a WaveformDB, or v1's leftovers)
bool  gpod_wavedb_exists(const char* mountpoint_);

guint  gpod_wavedb_count(const struct gpod_wavedb* db_);
// the i-th entry in dbid order; valid until the next change
const struct gpod_wavedb_entry*  gpod_wavedb_at(const struct gpod_wavedb* db_, guint i_);
const struct gpod_wavedb_entry*  gpod_wavedb_find(const struct gpod_wavedb* db_, uint64_t dbid_);
// of the file last read or written, 0 for none
uint32_t  gpod_wavedb_generation(const struct gpod_wavedb* db_);

/* The record of an entry (n_ bytes, valid until the next change), NULL if it
 * lies outside the file or isn't a valid NTWV v1 record (*why_, if given, says
 * what: static)
 */
const guint8*  gpod_wavedb_record(const struct gpod_wavedb* db_, const struct gpod_wavedb_entry* e_, size_t* n_, const char** why_);

/* Add or replace the track's record (an NTWV v1 record of 12 + bars bytes,
 * bars <= 512, each bar 1..half_height), in the file at the next commit.  0,
 * or EINVAL, ENOSPC (65535 entries already).
 */
int  gpod_wavedb_put(struct gpod_wavedb* db_, uint64_t dbid_, const guint8* record_, size_t n_);

// drop the track's entry: true if there was one
bool  gpod_wavedb_drop(struct gpod_wavedb* db_, uint64_t dbid_);

/* there are changes the file on disk doesn't have: entries put or dropped, or
 * what's there is no v2 WaveformDB or v1 left data files
 */
bool  gpod_wavedb_dirty(const struct gpod_wavedb* db_);

/* Write the whole file (WaveformDB.tmp, renamed over WaveformDB; an empty
 * database is the header alone), then delete v1's W*.wvd data files.  Nothing
 * to do when nothing changed.  0, or an errno (*err_ then says what: g_free
 * it).
 */
int  gpod_wavedb_commit(struct gpod_wavedb* db_, char** err_);

#ifdef __cplusplus
}
#endif

#endif
