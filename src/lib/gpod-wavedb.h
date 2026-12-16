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

/* WaveformDB v1: the seek bar waveforms on the iPod, packed like the artwork
 * (ArtworkDB + .ithmb), as bluewheel's firmware reads them:
 *
 *   iPod_Control/Waveforms/WaveformDB   the index
 *   iPod_Control/Waveforms/Wn.wvd       data: fixed-size slots of NTWV v1 records
 *
 * The index, all little-endian Apple style mh** chunks (tag, u32 header_len):
 *   mhwd (64)  total_len, version 1, file_count, entry_count, generation
 *   mhwf (16)  per data file: u16 file_no (n of Wn.wvd), u32 slot_size (12 + bars)
 *   mhwi (32)  per track, sorted by dbid, unique: u64 dbid (the iTunesDB's),
 *              u32 path_key, u16 file_no, u32 slot
 *
 * Writes are copy on write: new records go into slots the index on disk doesn't
 * use, the data is flushed, then the whole index is written to WaveformDB.tmp
 * and renamed over WaveformDB; only then are the slots it no longer uses
 * zeroed.  Not thread safe: callers serialise.
 */

#define GPOD_WAVEDB_DIR      "iPod_Control/Waveforms"
#define GPOD_WAVEDB_INDEX    "WaveformDB"
#define GPOD_WAVEDB_VERSION  1
#define GPOD_WAVEDB_MAX_ENTRIES  65535
#define GPOD_WAVEDB_MAX_BARS     512

struct gpod_wavedb_entry {
    uint64_t  dbid;
    uint32_t  path_key;
    uint16_t  file_no;
    uint32_t  slot;
};

struct gpod_wavedb;

/* The database of the iPod at mountpoint_; empty when there is none or it
 * can't be read (*warn_, if given, then says why: g_free it).  Never NULL.
 */
struct gpod_wavedb*  gpod_wavedb_open(const char* mountpoint_, char** warn_);
void  gpod_wavedb_close(struct gpod_wavedb* db_);

// the iPod already has a WaveformDB (or a Waveforms directory)
bool  gpod_wavedb_exists(const char* mountpoint_);

guint  gpod_wavedb_count(const struct gpod_wavedb* db_);
// entries in dbid order; valid until the next change
const struct gpod_wavedb_entry*  gpod_wavedb_entries(const struct gpod_wavedb* db_);
const struct gpod_wavedb_entry*  gpod_wavedb_find(const struct gpod_wavedb* db_, uint64_t dbid_);
// slot size of a data file, 0 if the index doesn't list it
uint32_t  gpod_wavedb_slot_size(const struct gpod_wavedb* db_, uint16_t file_no_);

/* The record an entry points at (g_free it), NULL if it can't be read or isn't
 * a valid NTWV v1 record filling its slot (*why_, if given, says what: static)
 */
guint8*  gpod_wavedb_read(struct gpod_wavedb* db_, const struct gpod_wavedb_entry* e_, size_t* n_, const char** why_);

/* Add or replace the track's record (an NTWV v1 record of 12 + bars bytes,
 * bars <= 512): written to a free slot now, in the index at the next commit.
 * 0, or an errno.
 */
int  gpod_wavedb_put(struct gpod_wavedb* db_, uint64_t dbid_, const char* ipod_path_, const guint8* record_, size_t n_);

// keep an entry's path_key in step with the track's file; true if it changed
bool  gpod_wavedb_set_path(struct gpod_wavedb* db_, uint64_t dbid_, const char* ipod_path_);

// drop the track's entry: true if there was one
bool  gpod_wavedb_drop(struct gpod_wavedb* db_, uint64_t dbid_);

// there are changes the index on disk doesn't have
bool  gpod_wavedb_dirty(const struct gpod_wavedb* db_);

/* Flush the data, write the index (WaveformDB.tmp renamed over WaveformDB),
 * then free the slots it no longer uses and delete data files it doesn't list.
 * Repacks a data file more than a quarter free when compact_.  Nothing to do
 * when nothing changed.  0, or an errno (*err_ then says what: g_free it).
 */
int  gpod_wavedb_commit(struct gpod_wavedb* db_, bool compact_, char** err_);

// bluewheel's key for a track's file: FNV-1a over "Fxx/name", lowercased
uint32_t  gpod_wavedb_path_key(const char* ipod_path_);

#ifdef __cplusplus
}
#endif

#endif
