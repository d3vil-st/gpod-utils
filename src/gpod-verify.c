/*
 *  Copyright (C) 2021 Ray <whatdoineed2do @ gmail com>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 */

#include <sys/types.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <ctype.h>
#include <getopt.h>
#include <signal.h>
#include <unistd.h>

#include <glib.h>
#include <glib/gstdio.h>

#include <gpod/itdb.h>

#include "lib/gpod-utils.h"
#include "lib/gpod-ffmpeg.h"
#include "lib/gpod-waveform.h"
#include "lib/gpod-wavedb.h"
#include "version.h"


#define GPOD_MODE_LS  1<<0
#define GPOD_MODE_DB  1<<1
#define GPOD_MODE_FS  1<<2
#define GPOD_MODE_CKSUM  1<<3
#define GPOD_MODE_CKSUM_REGEN  1<<4


/* Ctrl-C (SIGINT, SIGTERM, SIGHUP) stops the run as gpod-cp's does: the tracks
 * in hand are finished, the rest skipped, what was done is saved, and the run
 * ends with the stopped: line (gpod-signal.h).  A second one quits at once:
 * what the saves so far wrote stays.
 */

/* For the stopped: line, the pass the signal cut short: the files' (check,
 * -a, -d), the checksums' (-c/-C) or the waveforms' (-G).  A pass reached once
 * stopping only takes over if the one before it was done in full, so that the
 * line shows the work left undone.
 */
static struct {
    guint  done;
    guint  total;
} progress = { 0, 0 };

static bool  _pass_begin(guint total_)
{
    if (gpod_stop && progress.done < progress.total) {
	return false;
    }
    progress.done = 0;
    progress.total = total_;
    return true;
}

// the last save that failed, for the stopped: line; a later one that worked clears it
static char*  save_err = NULL;

static void  _save_result(const char* what_, const char* err_)
{
    g_free(save_err);
    save_err = err_ ? g_strdup_printf("%s: %s", what_, err_) : NULL;
}

static int  _itdb_save(Itdb_iTunesDB* itdb_)
{
    GError*  error = NULL;
    itdb_write(itdb_, &error);
    if (error) {
	g_printerr("failed to write iPod database - %s\n", error->message ? error->message : "<unknown error>");
	_save_result("iTunesDB", error->message ? error->message : "<unknown error>");
	g_error_free(error);
	return 1;
    }
    _save_result("iTunesDB", NULL);
    return 0;
}


static gint  _track_path_cmp(gconstpointer x_, gconstpointer y_)
{
    return strcmp((const char*)x_, (const char*)y_);
}

static Itdb_Track*  _track(const char* file_, char** err_, Itdb_IpodGeneration idevice_, bool sanitize_)
{
    struct gpod_ff_media_info  mi;
    gpod_ff_media_info_init(&mi);
    mi.native_flac = true;  // flac already on iPod is there intentionally
    struct gpod_ff_coverart coverart;
    mi.coverart = coverart;

    if (gpod_ff_scan(&mi, file_, idevice_, err_) < 0) {
	if (!mi.has_audio) {
            if (*err_) {
                const char*  err = "no audio - ";
                char*  tmp = (char*)malloc(strlen(*err_) + strlen(err) +1);
                sprintf(tmp, "%s%s", err, *err_);
                free(*err_);
                *err_ = tmp;
            }
            else {
                *err_ = strdup("no audio");
            }
	}
        gpod_ff_media_info_free(&mi);
        return NULL;
    }

    Itdb_Track*  track = gpod_ff_meta_to_track(&mi, 0, sanitize_);

    gpod_ff_media_info_free(&mi);
    g_free(coverart.data);
    coverart.data = NULL;

    gpod_store_cksum(track, file_);
    return track;
}


struct Stats {
    unsigned  ttl;
    size_t  rm_bytes;
    size_t  add_bytes;
    size_t  orphan_bytes;
    gint64  cksum_time;  // µs, of all the threads
} stats = { 0, 0, 0, 0, 0 };


/* -c/-C: the checksums live in the iTunesDB's tracks (gpod_saved_cksum()), so
 * the iTunesDB is written every sync_limit of them, by the thread that makes
 * that one, and at the end.  A file is hashed away from the lock; its track and
 * the iTunesDB are only touched under it, so a write never meets a track half
 * done.
 */
struct _cksum_pool_args {
    const char* mountpoint;
    Itdb_iTunesDB*  itdb;

    unsigned short  sync_limit;

    struct Stats*  stats;
    uint32_t*  checksumed;
    guint  ttl;
    gint64  start;   // of the pass, for the ETA
    guint  unsaved;  // checksums the iTunesDB on the iPod doesn't have yet
    GMutex  lck;
};


static void  _cksum_thread(gpointer args_, gpointer pool_args_)
{
    Itdb_Track*  track = args_;
    struct _cksum_pool_args*  pool_args = pool_args_;

    if (gpod_stop) {
	return;
    }

    g_mutex_lock(&pool_args->lck);
    char*  ipod_path = g_strdup(track->ipod_path);
    g_mutex_unlock(&pool_args->lck);
    itdb_filename_ipod2fs(ipod_path);
    char*  resolved_path = g_build_filename(pool_args->mountpoint, ipod_path, NULL);

    const gint64  then = g_get_monotonic_time();
    const guint  cksum = gpod_hash_file(resolved_path);
    const gint64  now = g_get_monotonic_time();

    g_mutex_lock(&pool_args->lck);
    {
	const guint  existing = gpod_saved_cksum(track);
	if (existing > 0 && existing != cksum) {
	    g_print("checksumed id=%5u path=%s -> %u (updating from %u)\n", track->id, resolved_path, cksum, existing);
	}
	g_debug("checksumed %s -> %u  %u\n", resolved_path, track->id, cksum);
	gpod_set_cksum(track, cksum);

	pool_args->stats->cksum_time += now - then;
	++pool_args->unsaved;

	if (++*(pool_args->checksumed) % pool_args->sync_limit == 0 && *(pool_args->checksumed) < pool_args->ttl) {
	    char  eta[32];
	    g_print("checksumed %u / %u%s, saving\n", *(pool_args->checksumed), pool_args->ttl,
		    gpod_eta(eta, pool_args->start, *(pool_args->checksumed), pool_args->ttl));
	    if (_itdb_save(pool_args->itdb) == 0) {
		pool_args->unsaved = 0;
	    }
	}
    }
    g_mutex_unlock(&pool_args->lck);

    g_free(resolved_path);
    g_free(ipod_path);
}

// -c: those without a checksum (again after an interrupted run), -C: all
static bool  _cksum_wanted(const Itdb_Track* track_, const unsigned mode_)
{
    return (mode_ & GPOD_MODE_CKSUM && gpod_saved_cksum(track_) == 0) || mode_ & GPOD_MODE_CKSUM_REGEN;
}


/* fs form iPod path (/iPod_Control/Music/F12/x.m4a) -> track, for the tracks
 * now in the db
 */
static GHashTable*  _db_paths(Itdb_iTunesDB* itdb_)
{
    GHashTable*  paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (GList* i=itdb_playlist_mpl(itdb_)->members; i; i=i->next)
    {
	Itdb_Track*  track = (Itdb_Track*)i->data;
	if (track->ipod_path == NULL) {
	    continue;
	}
	char*  path = g_strdup(track->ipod_path);
	itdb_filename_ipod2fs(path);
	if (g_hash_table_contains(paths, path)) {
	    g_free(path);
	    continue;
	}
	g_hash_table_insert(paths, path, track);
    }
    return paths;
}

/* The waveforms, in the iPod's WaveformDB (gpod-wavedb.h), keyed by dbid, for
 * music tracks only (gpod_wave_music()).  Never writes the iTunesDB.  The
 * WaveformDB is written every sync_limit tracks, by the thread that does that
 * one, under the lock, and at the end.
 */
struct _wave_gen_args {
    const char*  mountpoint;
    struct gpod_wave_stats*  stats;
    struct gpod_wavedb*  db;
    unsigned short  sync_limit;
    guint  done;
    guint  ttl;
    gint64  start;  // of the pass, for the ETA
    GMutex  lck;
};

static void  _wave_gen_thread(gpointer track_, gpointer args_)
{
    const Itdb_Track*  track = (const Itdb_Track*)track_;
    struct _wave_gen_args*  args = (struct _wave_gen_args*)args_;

    if (gpod_stop) {
	return;
    }

    char*  ipod_path = g_strdup(track->ipod_path);
    itdb_filename_ipod2fs(ipod_path);
    char*  file = g_build_filename(args->mountpoint, ipod_path, NULL);

    guint8*  data = NULL;
    size_t  n = 0;
    char*  err = NULL;
    const int  ret = gpod_ff_waveform(file, &data, &n, &err);

    g_mutex_lock(&args->lck);
    if (ret < 0) {
	gpod_wave_skip(ipod_path, args->stats, "cannot generate: %s", err ? err : "<unknown error>");
    }
    else {
	const int  werr = gpod_wavedb_put(args->db, track->dbid, data, n);
	if (werr) {
	    gpod_wave_skip(ipod_path, args->stats, "write failed: %s", strerror(werr));
	}
	else {
	    ++args->stats->written;
	}
    }
    if (++args->done % args->sync_limit == 0 && args->done < args->ttl) {
	char*  cerr = NULL;
	if (gpod_wavedb_commit(args->db, &cerr)) {
	    g_print("waveforms: cannot write the WaveformDB: %s\n", cerr);  // tried again at the next save
	    _save_result("WaveformDB", cerr);
	}
	else {
	    char  eta[32];
	    g_print("waveforms: generated %u / %u%s, saved\n", args->done, args->ttl, gpod_eta(eta, args->start, args->done, args->ttl));
	}
	g_free(cerr);
    }
    g_mutex_unlock(&args->lck);

    g_free(err);
    g_free(data);
    g_free(file);
    g_free(ipod_path);
}

static GHashTable*  _db_dbids(Itdb_iTunesDB* itdb_)
{
    GHashTable*  dbids = g_hash_table_new(g_int64_hash, g_int64_equal);
    for (GList* i=itdb_playlist_mpl(itdb_)->members; i; i=i->next) {
	Itdb_Track*  track = (Itdb_Track*)i->data;
	g_hash_table_insert(dbids, &track->dbid, track);
    }
    return dbids;
}

static struct gpod_wavedb*  _wavedb_open(const char* mountpoint_, const char* then_)
{
    char*  warn = NULL;
    struct gpod_wavedb*  db = gpod_wavedb_open(mountpoint_, &warn);
    if (warn) {
	g_print("waveforms: %s, %s\n", warn, then_);
	g_free(warn);
    }
    return db;
}

/* -G (generate_) or -d: drop the entries of tracks no longer in the iTunesDB
 * or that aren't music, and with generate_ make again the entries that aren't
 * valid and make the missing ones of music tracks from the files on the iPod,
 * writing the whole WaveformDB every sync_limit_ of them.  Then it is written
 * again, if anything changed.  0, or 1 if it can't be written.
 */
static int  _wavedb_sync(Itdb_iTunesDB* itdb_, const char* mountpoint_, bool generate_, unsigned short threads_, unsigned short sync_limit_)
{
    struct gpod_wave_stats  wstats = { 0 };
    struct gpod_wavedb*  db = _wavedb_open(mountpoint_, "starting a new WaveformDB");
    GHashTable*  db_paths = _db_paths(itdb_);
    GHashTable*  dbids = _db_dbids(itdb_);

    // the entries as they were: drops change the db's
    GArray*  entries = g_array_new(FALSE, FALSE, sizeof(uint64_t));
    for (guint i=0; i<gpod_wavedb_count(db); ++i) {
	g_array_append_val(entries, gpod_wavedb_at(db, i)->dbid);
    }
    for (guint i=0; i<entries->len; ++i)
    {
	const uint64_t  dbid = g_array_index(entries, uint64_t, i);
	const Itdb_Track*  track = g_hash_table_lookup(dbids, &dbid);
	if (track == NULL || !gpod_wave_music(track->mediatype)) {
	    gpod_wavedb_drop(db, dbid);
	    g_print("waveform: deleted dbid 0x%016" G_GINT64_MODIFIER "x%s\n", (guint64)dbid, track ? ": not music" : "");
	    ++wstats.deleted;
	    continue;
	}

	if (generate_) {
	    size_t  n = 0;
	    const char*  bad = NULL;
	    if (gpod_wavedb_record(db, gpod_wavedb_find(db, dbid), &n, &bad) == NULL) {
		char*  ipod_path = g_strdup(track->ipod_path);
		itdb_filename_ipod2fs(ipod_path);
		gpod_wave_skip(ipod_path, &wstats, "%s, making it again", bad);
		gpod_wavedb_drop(db, dbid);
		g_free(ipod_path);
	    }
	    else {
		++wstats.unchanged;
	    }
	}
    }
    g_array_free(entries, TRUE);

    if (generate_)
    {
	GSList*  todo = NULL;
	GHashTableIter  it;
	gpointer  key, value;
	g_hash_table_iter_init(&it, db_paths);
	while (g_hash_table_iter_next(&it, &key, &value)) {
	    const Itdb_Track*  track = (const Itdb_Track*)value;
	    if (gpod_wave_music(track->mediatype) && gpod_wavedb_find(db, track->dbid) == NULL) {
		todo = g_slist_prepend(todo, value);
	    }
	}

	struct _wave_gen_args  args = { mountpoint_, &wstats, db, sync_limit_, 0, g_slist_length(todo), g_get_monotonic_time() };
	g_mutex_init(&args.lck);
	const bool  counted = _pass_begin(args.ttl);
	if (todo && !gpod_stop) {
	    g_print("waveforms: generating %u over %u threads\n", args.ttl, threads_);
	    GThreadPool*  tp = g_thread_pool_new(_wave_gen_thread, &args, threads_, TRUE, NULL);
	    for (GSList* i=todo; i; i=i->next) {
		g_thread_pool_push(tp, i->data, NULL);
	    }
	    g_thread_pool_free(tp, FALSE, TRUE);
	}
	if (args.done < args.ttl) {
	    g_print("waveforms: interrupted, %u of %u not generated (-G again makes them)\n", args.ttl - args.done, args.ttl);
	}
	if (counted) {
	    progress.done = args.done;
	}
	g_mutex_clear(&args.lck);
	g_slist_free(todo);
    }

    int  ret = 0;
    char*  err = NULL;
    if (gpod_wavedb_commit(db, &err)) {
	g_print("waveforms: cannot write the WaveformDB: %s\n", err);
	ret = 1;
    }
    _save_result("WaveformDB", err);
    g_free(err);

    gpod_wave_summary(&wstats);

    g_hash_table_destroy(dbids);
    g_hash_table_destroy(db_paths);
    gpod_wavedb_close(db);
    return ret;
}

/* -w: list the WaveformDB's entries and check them; writes nothing */
static void  _wavedb_list(Itdb_iTunesDB* itdb_, const char* mountpoint_)
{
    struct gpod_wavedb*  db = _wavedb_open(mountpoint_, "counted as empty");
    GHashTable*  dbids = _db_dbids(itdb_);
    unsigned  ok = 0, invalid = 0, orphaned = 0;
    char  why[128];

    for (guint i=0; i<gpod_wavedb_count(db); ++i)
    {
	const struct gpod_wavedb_entry*  e = gpod_wavedb_at(db, i);
	const Itdb_Track*  track = g_hash_table_lookup(dbids, &e->dbid);
	char*  ipod_path = track ? g_strdup(track->ipod_path) : NULL;
	if (ipod_path) {
	    itdb_filename_ipod2fs(ipod_path);
	}

	size_t  n = 0;
	const char*  bad = NULL;
	const guint8*  rec = gpod_wavedb_record(db, e, &n, &bad);
	char  info[64] = "";
	if (rec) {
	    snprintf(info, sizeof(info), "%ux±%u %ums", (unsigned)rec[5] | (unsigned)rec[6] << 8, rec[7],
		     (unsigned)rec[8] | (unsigned)rec[9] << 8 | (unsigned)rec[10] << 16 | (unsigned)rec[11] << 24);
	    if (track && gpod_wave_check(rec, n, track->tracklen, why, sizeof(why))) {
		bad = why;
	    }
	}
	if (track && !bad && !gpod_wave_music(track->mediatype)) {
	    snprintf(why, sizeof(why), "not music (mediatype 0x%x)", track->mediatype);
	    bad = why;
	}

	const char*  status = track == NULL ? "ORPHAN" : bad ? "INVALID" : "ok";
	g_print("0x%016" G_GINT64_MODIFIER "x  @0x%-6x %4u  %-7s %-16s %s%s%s\n", (guint64)e->dbid, e->offset, e->size,
		status, info, ipod_path ? ipod_path : "-", bad ? " - " : "", bad ? bad : "");

	if (track == NULL)  ++orphaned;
	else if (bad)       ++invalid;
	else                ++ok;
	g_free(ipod_path);
    }

    unsigned  without = 0, tracks = 0;
    for (GList* i=itdb_playlist_mpl(itdb_)->members; i; i=i->next) {
	const Itdb_Track*  track = (const Itdb_Track*)i->data;
	if (gpod_wave_music(track->mediatype)) {
	    ++tracks;
	    without += gpod_wavedb_find(db, track->dbid) ? 0 : 1;
	}
    }
    g_print("waveforms: %u entries, %u ok, %u invalid, %u orphaned; %u of %u tracks without one\n",
	    gpod_wavedb_count(db), ok, invalid, orphaned, without, tracks);

    g_hash_table_destroy(dbids);
    gpod_wavedb_close(db);
}


void  _usage(char* argv0_)
{
    char *basename = g_path_get_basename (argv0_);
    g_print ("%s: %s-%s\n", basename, GIT_TAG, GIT_COMMIT);

    GSList*  supported = gpod_supported();
    g_print("  supported:\n");
    for (GSList* s=supported; s; s=s->next) {
        g_print("    %s\n", (const char*)s->data);
    }
    g_slist_free(supported);

    g_print ("usage: %s -M <dir ipod mount> OPTIONS\n"
             "\n"
             "    validates the integrity of the iTunesDB (entries in iTunesDB compared to filessystem)\n"
             "    will [CLEAN] db of entries that don't have filesystem entries and optionally add/remove\n"
             "    files on filesystem but not in db\n"
             "\n"
             "    -M  --mount-point  <dir>   location of iPod data, as directory mount point or\n"
             "                               as a iTunesDB file  \n"
             "                               default: $IPOD_MOUNT_POINT, else /run/media/$USER/IPOD\n"
             "    -a  --add                  [ADD]   sync iTunesDB as files on device\n"
             "                               all files on device will have entry to db\n"
             "    -d  --delete               [REMVE] sync files iTunesDB as files on device\n"
             "                               all db entries must have corresponding file on device\n"
             "                               db entries with no files are removed\n"
	     "    -c  --checksum-missing     generate missing cksums for all files on device\n"
	     "    -C  --checksum-regen       regenerate cksums for all files on device\n"
	     "    -T  --checksum-threads     threads making the cksums and the waveforms (-G),\n"
	     "                               default: 4, at most twice the number of CPUs\n"
	     "    -n  --checksum-sync  <n>   save every N tracks done, and at the end: the iTunesDB with\n"
	     "                               the cksums (-c/-C), the WaveformDB (-G); default 100.  Ctrl-C\n"
	     "                               saves all that was done; a run killed loses fewer than N tracks,\n"
	     "                               and -c/-G run again do only the tracks still without one\n"
	     "    -S  --sanitize             disable text sanitization; chars like ’ to '\n"
	     "    -G  --waveforms-generate   only the seek bar waveforms, in the iPod's WaveformDB (iPod_Control/Waveforms/\n"
	     "                               WaveformDB, v2): make them from the audio (its loudness) for music tracks\n"
	     "                               without one or with a broken one, over -T threads; drop those of tracks no\n"
	     "                               longer in the iTunesDB or that aren't music (podcasts, audiobooks, videos...).\n"
	     "                               Doesn't write the iTunesDB, can't be combined with -a/-d/-c/-C\n"
	     "    -w  --waveforms-list       list the WaveformDB's entries and check them; writes nothing\n"
	     "                               (-d also drops the entries of tracks no longer in the iTunesDB or not music)\n"
	     "\n"
	     "    SIGINT/SIGTERM/SIGHUP: the tracks in hand are finished, the rest skipped, all that was done\n"
	     "    saved, then a last line 'stopped: interrupted by signal, <done> of <total> done, saved' and\n"
	     "    exit status 130; a second signal quits at once.  -a/-d/-c/-C/-G on an iPod mounted read-only\n"
	     "    stop before any work, exit status 1\n"
             , basename);
    g_free (basename);
    exit(-1);
}

int main (int argc, char *argv[])
{
    GError *error = NULL;
    Itdb_iTunesDB*  itdb = NULL;
    Itdb_Device*  itdev = NULL;
    int  ret = 0;

    struct {
        const char*  itdb_path;
        unsigned  mode;
	bool  sanitize;
	unsigned short  threads;
	unsigned short  sync_limit;
	bool  waveforms;
	bool  waveforms_list;
    } opts = { NULL, 0, true, 4, 100, false, false };
    // 4 by default: more readers seek a spinning iPod disk more
    const long  cpus = sysconf(_SC_NPROCESSORS_ONLN);
    const unsigned short  max_threads = cpus > 0 ? (unsigned short)cpus*2 : 2;


    const struct option  long_opts[] = {
	{ "mount-point", 	1, 0, 'M' },

	{ "add", 		0, 0, 'a' },
	{ "delete",		0, 0, 'd' },
	{ "checksum-missing",	0, 0, 'c' },
	{ "checksum-regen",	0, 0, 'C' },
	{ "checksum-threads",	1, 0, 'T' },
	{ "checksum-sync",	1, 0, 'n' },
	{ "santize", 		2, 0, 'S' },
	{ "waveforms-generate",	0, 0, 'G' },
	{ "waveforms-list",	0, 0, 'w' },
	{ "help", 		0, 0, 'h' },
	{ 0, 0, 0, 0 }
    };
    char  opt_args[1+ sizeof(long_opts)*3] = { 0 };
    {
	char*  og = opt_args;
	const struct option* op = long_opts;
	while (op->name) {
	    *og++ = op->val;
	    if (op->has_arg != no_argument) {
		*og++ = ':';
	        if (op->has_arg == optional_argument) {
	            *og++ = ':';
	        }
	    }
	    ++op;
	}
    }


    int  c;
    while ( (c=getopt_long(argc, argv, opt_args, long_opts, NULL)) != -1)
    {
        switch (c) {
            case 'M':  opts.itdb_path = optarg;  break;
            case 'a':  opts.mode |= GPOD_MODE_FS;  break;
            case 'd':  opts.mode |= GPOD_MODE_DB;  break;
	    case 'c':  opts.mode |= GPOD_MODE_CKSUM; break;
	    case 'C':  opts.mode |= GPOD_MODE_CKSUM_REGEN; break;
	    case 'n':
	    {
		const long  n = atol(optarg);
		if (n < 1 || n > USHRT_MAX) {
		    g_printerr("-n/--checksum-sync needs a number of tracks, 1 to %u\n", USHRT_MAX);
		    return 2;
		}
		opts.sync_limit = (unsigned short)n;
	    } break;
	    case 'G':  opts.waveforms = true; break;
	    case 'w':  opts.waveforms_list = true; break;
	    case 'T':
	    {
		// as gpod-cp's: at most twice the CPUs
		opts.threads = (unsigned short)atoi(optarg);
		if (opts.threads > max_threads) {
		    opts.threads = max_threads;
		}
		if (opts.threads < 1) {
		    opts.threads = 1;
		}
	    } break;

            case 'S':
            {
                opts.sanitize = false;
                if (optarg) {
                    if      (toupper(*optarg) == 'Y')  opts.sanitize = true;
                    else if (toupper(*optarg) == 'N')  opts.sanitize = false;
                }
            } break;

            case 'h':
            default:
                _usage(argv[0]);
        }
    }

    if ((opts.waveforms || opts.waveforms_list) && opts.mode) {
	g_printerr("-G/--waveforms-generate and -w/--waveforms-list can't be combined with -a/-d/-c/-C\n");
	return 2;
    }
    if (opts.waveforms && opts.waveforms_list) {
	g_printerr("-G/--waveforms-generate can't be combined with -w/--waveforms-list\n");
	return 2;
    }

    char  mountpoint[PATH_MAX] = { 0 };
    if (opts.itdb_path == NULL) {
        opts.itdb_path = gpod_default_mountpoint(mountpoint, sizeof(mountpoint));
    }
    else {
	strcpy(mountpoint, opts.itdb_path);
    }

    /* before any work: on an iPod mounted read-only the writes would fail,
     * maybe after hours of -G or -c.  A check alone runs, writing nothing
     */
    const bool  writes = (opts.mode & (GPOD_MODE_FS | GPOD_MODE_DB | GPOD_MODE_CKSUM | GPOD_MODE_CKSUM_REGEN)) || opts.waveforms;
    const bool  writable = gpod_writable(writes ? "gpod-verify" : NULL, opts.itdb_path);
    if (writes && !writable) {
	return 1;
    }

    gpod_setlocale();
    if (!opts.waveforms_list) {
	gpod_signals_init(true);
    }

    if (g_file_test(opts.itdb_path, G_FILE_TEST_IS_DIR)) {
        itdb = itdb_parse (opts.itdb_path, &error);
        itdev = itdb_device_new();
        itdb_device_set_mountpoint(itdev, opts.itdb_path);
    }

    if (error)
    {
        if (error->message) {
            g_printerr("failed to prase iTunesDB via %s - %s\n", opts.itdb_path, error->message);
        }
        g_error_free (error);
        error = NULL;
        return -1;
    }

    if (itdb == NULL) {
        g_print("failed to open iTunesDB via %s\n", opts.itdb_path);
        return -1;
    }

    if (mountpoint[strlen(mountpoint)-1] != '/') {
        strcat(mountpoint, "/");
    }

    Itdb_Playlist*  mpl = itdb_playlist_mpl(itdb);
    const uint32_t  dbcount = g_list_length(mpl->members);

    gchar*  musicdir = itdb_get_music_dir(mountpoint);
    gchar*  p = musicdir + strlen(musicdir);
    while (p > musicdir && *p == '/') {
        *p-- = '\0';
    }

    GSList*  files = NULL;
    gpod_walk_dir(musicdir, &files);

    g_free(musicdir);
    musicdir = NULL;

    if (opts.waveforms || opts.waveforms_list) {
	if (opts.waveforms) {
	    ret = _wavedb_sync(itdb, mountpoint, true, opts.threads, opts.sync_limit);
	    if (gpod_stop) {
		ret = gpod_stopped(progress.done, progress.total, save_err);
	    }
	}
	else {
	    _wavedb_list(itdb, mountpoint);
	}

	g_slist_free_full(files, g_free);
	if (itdev) {
	    itdb_device_free(itdev);
	}
	itdb_free(itdb);
	g_free(save_err);
	return ret;
    }

    const uint32_t  fscount = g_slist_length(files);

    const Itdb_IpodInfo*  ipodinfo = itdb_device_get_ipod_info(itdev);
    // a check alone on an iPod mounted read-only reports, writes nothing
    const bool  supported = gpod_write_supported(ipodinfo) && writable;

    g_print("validating tracks from iPod %s %s, currently %u/%u db/filesystem tracks%s\n",
             itdb_info_get_ipod_generation_string(ipodinfo->ipod_generation),
             ipodinfo->model_number,
             dbcount, fscount,
             !writable ? " - iPod read-only, DB updates NOT made" : supported ? "" : " - DB updates NOT supported");

    uint32_t  removed = 0;
    uint32_t  added = 0;
    uint32_t  orphaned = 0;
    uint32_t  checksumed = 0;
    char  path[PATH_MAX] = { 0 };
    strcpy(path, mountpoint);
    char*  pbase = path+strlen(mountpoint)-1;
    Itdb_Track*  track;

    /* initial cleanup for stuff that in db and not on fs
     */
    GHashTable*  hash = g_hash_table_new(g_str_hash, g_str_equal);
    GSList*  clean = NULL;
    for (GList* it=mpl->members; it!=NULL; it=it->next)
    {
	track = (Itdb_Track *)it->data;
	itdb_filename_ipod2fs(track->ipod_path);
	if (!g_hash_table_insert(hash, track->ipod_path, track))
	{
	    /* theres already something with the same file name -- this is wrong
	     * drop it
	     */
	}
	else
	{
	    strcpy(pbase, track->ipod_path);

	    if (g_slist_find_custom(files, path, _track_path_cmp) != NULL) {
		// all good - in db and on fs
		continue;
	    }
	    // in db, not on fs.. can't recover this, drop from db
	}
	clean = g_slist_append(clean, track);
    }

    for (GSList* i=clean; i!=NULL; i=i->next)
    {
	track = (Itdb_Track*)i->data;

        g_print("CLEAN  %s -> { id=%d title='%s' artist='%s' album='%s' time_added=%u }\n",
                track->ipod_path, track->id, track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "", track->time_added);

        if (!supported) {
            continue;
        }
        ++removed;

	for (GList* j=itdb->playlists; j!=NULL; j=j->next) {
	    itdb_playlist_remove_track((Itdb_Playlist*)j->data, track);
	}

	if (itdb_track_has_thumbnails(track)) {
            itdb_track_remove_thumbnails(track);
        }

        itdb_track_remove(track);
        stats.rm_bytes += track->size;
    }
    if (clean) {
	g_slist_free(clean);
	clean = NULL;
    }

    const bool  files_counted = _pass_begin(fscount);
    for (GSList* i=files ; i!=NULL && !gpod_stop; i=i->next)
    {
        const char*  resolved_path = i->data;
        if (files_counted) {
            ++progress.done;
        }

        if ( (track = g_hash_table_lookup(hash, resolved_path+strlen(mountpoint)-1)) ) {
	    // name on fs is in (hash of paths) db
            continue;
        }

        track = NULL;

        /* not in db, on fs .. what to do
         */
        char*  err = NULL;
        track = _track(resolved_path, &err, ipodinfo->ipod_generation, opts.sanitize);
        if (!track) {
            free(err);
            ret = -1;
            continue;
        }

        if (opts.mode & GPOD_MODE_FS)
        {
            // trust filesystem, add back to db
            // no xcode, if its a supported file, add it back to db
            track->ipod_path = g_strdup(resolved_path+strlen(mountpoint)-1);

            g_print("ADD   %s -> { title='%s' artist='%s' album='%s' }\n",
                    track->ipod_path, track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "");
            stats.add_bytes += track->size;

            if (!supported) {
                continue;
            }
            ++added;
            itdb_filename_fs2ipod(track->ipod_path);
            itdb_track_add(itdb, track, -1);
            itdb_playlist_add_track(mpl, track, -1);
        }
        else
        {
            if (opts.mode & GPOD_MODE_DB)
            {
                // trust the db, remove from fs
                g_print("REMVE  %s -> { title='%s' artist='%s' album='%s' }\n",
                        resolved_path, track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "");
                ++removed;

                g_unlink(resolved_path);
                stats.rm_bytes += track->size;
            }
            else
            {
                g_print("ORPHN  %s -> { title='%s' artist='%s' album='%s' }\n",
                        resolved_path, track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "");
                ++orphaned;
                stats.orphan_bytes += track->size;
            }

            itdb_track_free(track);
            track = NULL;
        }
    }
    g_slist_free_full(files, g_free);
    files = NULL;
    g_hash_table_destroy(hash);
    hash = NULL;

    if (supported && (added || removed)) {
        g_print("sync'ing iPod ...\n");
        if (_itdb_save(itdb)) {
            ret = 1;
        }
    }

    // -d: the waveforms of tracks gone (or not music) go too, once the iTunesDB says so
    if ((opts.mode & GPOD_MODE_DB) && !(opts.mode & GPOD_MODE_FS) && ret == 0 &&
        gpod_wavedb_exists(mountpoint)) {
	ret = _wavedb_sync(itdb, mountpoint, false, opts.threads, opts.sync_limit);
    }


    // work on tracks that are now in master playlist in case of re-adds above
    const gint64  cksum_then = g_get_monotonic_time();
    if ( supported && (opts.mode & (GPOD_MODE_CKSUM | GPOD_MODE_CKSUM_REGEN)) )
    {
	GSList*  todo = NULL;
	if (argc == optind)
	{
	    for (GList* i=itdb_playlist_mpl(itdb)->members; i!=NULL; i=i->next) {
		if (_cksum_wanted(i->data, opts.mode)) {
		    todo = g_slist_prepend(todo, i->data);
		}
	    }
	}
	else
	{
	    GTree*  tree = itdb_track_id_tree_create(itdb);
	    while (optind < argc)
	    {
		const unsigned  track_id = atol(argv[optind++]);
		track = itdb_track_id_tree_by_id(tree, track_id);
		if (track && _cksum_wanted(track, opts.mode)) {
		    todo = g_slist_prepend(todo, track);
		}
	    }
	    itdb_track_id_tree_destroy(tree);
	}
	todo = g_slist_reverse(todo);

	struct _cksum_pool_args  pool_args = {
	    .mountpoint = mountpoint,
	    .itdb = itdb,
	    .sync_limit = opts.sync_limit,
	    .stats = &stats,
	    .checksumed = &checksumed,
	    .ttl = g_slist_length(todo),
	    .start = g_get_monotonic_time(),
	    .unsaved = 0
	};
	g_mutex_init(&pool_args.lck);

	const bool  counted = _pass_begin(pool_args.ttl);
	if (todo && !gpod_stop) {
	    g_print("checksuming %u tracks over %u threads\n", pool_args.ttl, opts.threads);
	    GThreadPool*  cksum_tp = g_thread_pool_new((GFunc)_cksum_thread, (void*)&pool_args, opts.threads, TRUE, NULL);
	    for (GSList* i=todo; i!=NULL; i=i->next) {
		g_thread_pool_push(cksum_tp, i->data, NULL);
	    }
	    g_thread_pool_free(cksum_tp, FALSE, TRUE);
	}
	g_mutex_clear(&pool_args.lck);
	g_slist_free(todo);

	if (counted) {
	    progress.done = checksumed;
	}
	if (checksumed < pool_args.ttl) {
	    g_print("interrupted, %u of %u tracks not checksumed\n", pool_args.ttl - checksumed, pool_args.ttl);
	}
	if (pool_args.unsaved) {
	    g_print("sync'ing iPod ...\n");
	    if (_itdb_save(itdb)) {
		ret = 1;
	    }
	}
    }
    const gint64  cksum_now = g_get_monotonic_time();


    char  add_size[32] = { 0 };
    gpod_bytes_to_human(add_size, sizeof(add_size), stats.add_bytes, true);
    char  rm_size[32] = { 0 };
    gpod_bytes_to_human(rm_size, sizeof(rm_size), stats.rm_bytes, true);
    char  orphan_size[32] = { 0 };
    gpod_bytes_to_human(orphan_size, sizeof(orphan_size), stats.orphan_bytes, true);

    char cksum_duration[32] = { 0 };
    gpod_duration(cksum_duration, 0, stats.cksum_time);

    char cksum_elapsed[32] = { 0 };
    gpod_duration(cksum_elapsed, cksum_then, cksum_now);


    g_print("iPod total tracks=%u  orphaned %u %s, removed %u %s, added %u %s, checksumed %u (total %s, elapsed %s)%s\n", g_list_length(itdb_playlist_mpl(itdb)->members), orphaned, orphan_size, removed, rm_size, added, add_size, checksumed, cksum_duration, cksum_elapsed, gpod_stop ? " -- interrupted" : "");

    if (gpod_stop) {
	// last, once all is written: for the caller (gpod-signal.h)
	ret = gpod_stopped(progress.done, progress.total, save_err);
    }

    if (itdev) {
        itdb_device_free(itdev);
    }
    itdb_free(itdb);
    g_free(save_err);

    return ret;
}
