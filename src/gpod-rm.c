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
 * iTunes and iPod are trademarks of Apple
 *
 * This product is not supported/written/published by Apple!
*/

#include "version.h"

#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <limits.h>
#include <ctype.h>
#include <stdarg.h>

#include <glib.h>
#include <glib/gstdio.h>
#include <gpod/itdb.h>

#include "lib/gpod-utils.h"
#include "lib/gpod-waveform.h"
#include "lib/gpod-wavedb.h"

/* A signal (SIGINT, SIGTERM, SIGHUP) stops taking new tracks: the one in hand
 * is removed, the iTunesDB and the WaveformDB written, and the run ends with
 * the stopped: line (gpod-signal.h).
 */
static struct {
    unsigned  done;
    unsigned  total;
} progress = { 0, 0 };


static bool  _remove_confirm(bool interactv_, const char* fmt_, ...)
{
    va_list  args;
    va_start(args, fmt_);
    g_vprintf(fmt_, args);
    va_end(args);

    if (interactv_)
    {
        g_print("  [y/N]: ");

	/* remember getchar() on the term will also get the '\n' on the next
	 * getchar() call - cheaply flush the buffer afterwards
	 * */
        int  c = getchar();
	bool  more = false;
	while (c != '\n' && c != EOF) {
	    const int  next = getchar();
	    if (next == '\n' || next == EOF) {
		break;
	    }
	    more = true;
	}
	if (more) {
	    c = 'n';
	}

	switch (c)
	{
	    case 'Y':
	    case 'y':
		return true;
		break;

	    case 'N':
	    case 'n':
	    default:
		return false;
		break;
	}
    }
    else {
        g_print("\n");
    }
    return true;

}

// the iPod's WaveformDB, if it has one: removed tracks' entries go
static struct gpod_wavedb*  wavedb = NULL;

static void  _remove_track(bool interactv_, Itdb_iTunesDB* itdb_, Itdb_Track* track_, uint64_t* removed_, size_t* bytes_, const unsigned current_, const unsigned N_)
{
    struct tm  tm;
    char dt[20];

    gmtime_r(&(track_->time_added), &tm);
    strftime(dt, 20, "%Y-%m-%dT%H:%M:%S", &tm);

    if (!_remove_confirm(interactv_,
            "[%3u/%u]  %s -> { id=%d title='%s' artist='%s' album='%s' time_added=%d (%s)  cksum=%ld has_coverart=%s",
	    current_, N_,
	    track_->ipod_path, track_->id, track_->title ? track_->title : "", track_->artist ? track_->artist : "", track_->album ? track_->album : "", track_->time_added, dt, gpod_saved_cksum(track_), itdb_track_has_thumbnails(track_) ? "yes" : "no") ) {
	return;
    }


    // remove from all playlists
    GList*  i;
    for (i = itdb_->playlists; i!=NULL; i=i->next) {
        Itdb_Playlist*  playlist = (Itdb_Playlist *)i->data;
        itdb_playlist_remove_track(playlist, track_);
    }

    char  path[PATH_MAX];
    sprintf(path, "%s/%s", itdb_get_mountpoint(track_->itdb), track_->ipod_path);
    g_unlink(path);
    *bytes_ += track_->size;
    if (wavedb) {
        gpod_wavedb_drop(wavedb, track_->dbid);
    }

    if (itdb_track_has_thumbnails(track_)) {
        itdb_track_remove_thumbnails(track_);
    }

    // remove (and free mem)
    itdb_track_remove(track_);
    ++(*removed_);
}

static void  _remove_playlist(bool interactv_, Itdb_iTunesDB* itdb_, Itdb_Playlist* playlist_, uint64_t* removed_, const unsigned current_, const unsigned N_)
{
    struct tm  tm;
    char dt[20];

    gmtime_r(&(playlist_->timestamp), &tm);
    strftime(dt, 20, "%Y-%m-%dT%H:%M:%S", &tm);

    if (!_remove_confirm(interactv_,
            "[%3u/%u]  %s -> { count=%d time_added=%d (%s)",
	    current_, N_,
	    playlist_->name, g_list_length(playlist_->members), playlist_->timestamp, dt)) {
	return;
    }

    // remove (and free mem)
    itdb_playlist_remove(playlist_);
    ++(*removed_);
}

static void  autoclean(bool interactv_, Itdb_iTunesDB* itdb_, uint64_t* removed_, size_t* bytes_)
{
    // cksum all files and remove the dupl, keeping the oldest

    struct gpod_track_fs_hash  tfsh;
    gpod_track_fs_hash_init(&tfsh, itdb_);


    GHashTable*  htbl = tfsh.tbl;

    gpointer  key;
    gpointer  value;

    // the duplicates first, for the stopped: line's total
    GSList*  dupls = NULL;
    GHashTableIter  i;
    g_hash_table_iter_init (&i, htbl);
    while (g_hash_table_iter_next(&i, &key, &value))
    {
        GSList*  l = (GSList*)value;
        if (g_slist_length(l) > 1)
        {
	    dupls = g_slist_prepend(dupls, l);
	    progress.total += g_slist_length(l) - 1;
	}
    }
    dupls = g_slist_reverse(dupls);

    for (GSList* d=dupls; d!=NULL && !gpod_stop; d=d->next)
    {
        GSList*  l = (GSList*)d->data;
        {
	    const Itdb_Track*  h = (Itdb_Track*)l->data;
	    const guint  h_cksum = gpod_saved_cksum(h);

            for (GSList* j=l->next; j!=NULL && !gpod_stop; j=j->next) {
		Itdb_Track*  track = (Itdb_Track*)j->data;
		const guint  t_cksum = gpod_saved_cksum(track);
		++progress.done;

		if (h->size == track->size &&
		     ( (h_cksum == 0 || t_cksum == 0) ||
			(t_cksum == h_cksum) )
		   )
		{
		    _remove_track(interactv_, itdb_, track, removed_, bytes_, *removed_+1, 0);
		}
		else {
                    g_print("[---]  ignoring, cksum/size mismatch %s -> { id=%d cksum=%ld size=%ld title='%s' artist='%s' album='%s' } vs %s -> { id=%d cksum=%ld size=%ld title='%s' artist='%s' album='%s' }\n",
			    h->ipod_path, h->id, h_cksum, h->size, h->title ? h->title : "", h->artist ? h->artist : "", h->album ? h->album : "",
			    track->ipod_path, track->id, t_cksum, track->size, track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "");

		}
            }
        }
    }
    g_slist_free(dupls);

    gpod_track_fs_hash_destroy(&tfsh);
}

void  _usage(const char* argv0_)
{
    char *basename = g_path_get_basename (argv0_);
    g_print ("%s: %s-%s\n", basename, GIT_TAG, GIT_COMMIT);

    GSList*  supported = gpod_supported();
    g_print("  supported:\n");
    for (GSList* s=supported; s; s=s->next) {
        g_print("    %s\n", (const char*)s->data);
    }
    g_slist_free(supported);

    g_print ("usage: %s  -M <dir ipod mount>  [ -a ] [ -i ] [-P] [ <file | ipod id> ... ]\n"
	     "\n"
	     "    Removes specified file(s) the iPod/iTunesDB\n"
	     "    -M <iPod dir>   location of iPod data as directoy mount point\n"
	     "                    default: $IPOD_MOUNT_POINT, else /run/media/$USER/IPOD\n"
	     "    -a              automatically purge duplicate files based on cksum leaving the track added first.  Must be first arg\n"
	     "    -i              interactive/confirmation for delete\n"
	     "    -P              removing playlists rather than files (accepts names only)\n"
	     "\n"
	     "    Filenames are provided relative to the iPod mountpoint; ie\n"
	     "      /iPod_Control/Music/F08/NCQQ.mp3\n\n"
	     "\n"
	     "    Filenames <-> tracks cab be determined using gpod-ls\n"
	     "\n"
	     "  SIGINT/SIGTERM/SIGHUP: no new tracks are removed, what was done is written, then a last\n"
	     "  line 'stopped: interrupted by signal, <done> of <total> done, saved' and exit status 130;\n"
	     "  a second signal quits at once.  An iPod mounted read-only: exit status 1, before any work\n",
	     basename);
    g_free (basename);
    exit(-1);
}


int
main (int argc, char *argv[])
{
    GError *error = NULL;
    Itdb_iTunesDB*  itdb = NULL;
    int  ret = 0;

    struct {
        const char*  itdb_path;
	bool  autoclean;
	bool  interactv;
        bool  playlists;
    } opts = { NULL, false, false, false };


    int c;
    while ( (c=getopt(argc, argv, "M:aiPhv")) != EOF) {
        switch (c) {
            case 'M':  opts.itdb_path = optarg;  break;
            case 'a':  opts.autoclean = true;  break;
            case 'i':  opts.interactv = true;  break;

            case 'P':  opts.playlists = true;  break;

            case 'v':
            case 'h':
            default:
                _usage(argv[0]);
        }
    }

    char  mountpoint[PATH_MAX] = { 0 };
    if (opts.itdb_path == NULL) {
        opts.itdb_path = gpod_default_mountpoint(mountpoint, sizeof(mountpoint));
    }
    else {
	    strcpy(mountpoint, opts.itdb_path);
    }

    if (mountpoint[strlen(mountpoint)-1] != '/') {
        strcat(mountpoint, "/");
    }


    if ( !(optind < argc) && !opts.autoclean && !opts.playlists) {
        g_printerr("no inputs\n");
        _usage(argv[0]);
    }

    // before any work: on an iPod mounted read-only the removals would fail
    if (!gpod_writable("gpod-rm", opts.itdb_path)) {
        return 1;
    }

    gpod_setlocale();
    gpod_signals_init(true);

    Itdb_Device*  itdev = NULL;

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

    if (gpod_wavedb_exists(opts.itdb_path)) {
        wavedb = gpod_wavedb_open(opts.itdb_path, NULL);
    }

    struct {
	uint32_t  music;
	uint32_t  video;
	uint32_t  other;
	size_t    bytes;
    } stats = { 0, 0, 0, 0 };


    // unlink track and remove from all playlists

    Itdb_Playlist*  mpl = itdb_playlist_mpl(itdb);
    const uint32_t  current = g_list_length(mpl->members);

    char  path[PATH_MAX];
    Itdb_Track*  track;
    GList*  it;

    uint64_t  removed = 0;
    uint64_t  requested = 0;


    const Itdb_IpodInfo*  ipodinfo = itdb_device_get_ipod_info(itdev);
    const bool  supported = gpod_write_supported(ipodinfo);

    g_print("removing tracks from iPod %s %s, currently %u tracks%s\n",
                itdb_info_get_ipod_generation_string(ipodinfo->ipod_generation),
                ipodinfo->model_number,
                current, supported ? "" : " - device NOT supportd");

    if (!supported) {
        ret = -1;
        goto cleanup;
    }

    if (opts.autoclean) {
        autoclean(opts.interactv, itdb, &removed, &stats.bytes);
    }
    char**  p = &argv[optind];
    const unsigned  N = argv+argc - p;
    progress.total += N;

    GTree*  tree = NULL;
    GHashTable*  hash = NULL;
    while (!gpod_stop && *p)
    {
        ++requested;
        ++progress.done;
        const char*  arg = *p++;

	// is it a path or an id
	const char*  d = arg;
	while (*d && isdigit(*d)) {
	    ++d;
	}

	if (*d)
	{
	    if (opts.playlists)
            {
                Itdb_Playlist*  playlist = itdb_playlist_by_name(itdb, (gchar*)arg);
                if (playlist && !itdb_playlist_is_mpl(playlist)) {
                    _remove_playlist(opts.interactv, itdb, playlist, &removed, requested, N);
                }
                else {
                    g_print("[%3u/%u]  %s -> { Not on iPod/iTunesDB }\n", requested, N, arg);
                }
                continue;
            }

            const char*  ipod_path = arg;

	    sprintf(path, "%s%s/%s", (*arg == '/' ? "" : "/"), mountpoint, ipod_path);


	    // find the corresponding track
	    track = NULL;
	    if (hash == NULL)
	    {
		hash = g_hash_table_new(g_str_hash, g_str_equal);
		for (it = mpl->members; it != NULL; it = it->next)
		{
		    track = (Itdb_Track *)it->data;
		    itdb_filename_ipod2fs(track->ipod_path);
		    g_hash_table_insert(hash, track->ipod_path, track);
		}
	    }
	    track = g_hash_table_lookup(hash, ipod_path);

	    if (track) {
		_remove_track(opts.interactv, itdb, track, &removed, &stats.bytes, requested, N);
	    }
	    else
	    {
		if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
		    g_printerr("[%3u/%u]  %s -> { Not on iPod/iTunesDB }\n", requested, N, ipod_path);
		}
		else {
		    if (_remove_confirm(opts.interactv,
				        "[%3u/%u]  %s -> { Not on iTunesDB }", requested, N, ipod_path)) {
			struct stat  st;
			stat(path, &st);
			g_unlink(path);
			++removed;
			stats.bytes += st.st_size;
		    }
		}
	    }
        }
	else
	{
	    if (tree == NULL) {
		tree = itdb_track_id_tree_create(itdb);
	    }

	    track = itdb_track_id_tree_by_id(tree, atol(arg));
	    if (track) {
		_remove_track(opts.interactv, itdb, track, &removed, &stats.bytes, requested, N);
	    }
	    else {
		g_print("[%3u/%u]  %s -> { Not on iPod/iTunesDB }\n", requested, N, arg);
	    }
	}
    }
    if (tree) {
	itdb_track_id_tree_destroy(tree);
	tree = NULL;
    }
    if (hash) {
	g_hash_table_destroy(hash);
	hash = NULL;
    }

    char*  save_err = NULL;
    if (removed)
    {
        const unsigned  spl_updated = gpod_spl_refresh(itdb);
        if (spl_updated) {
            g_print("re-evaluated smart playlists, %u updated\n", spl_updated);
        }

        g_print("sync'ing iPod ...\n");
        itdb_write(itdb, &error);

        if (error) {
            g_printerr("failed to write iPod database, %d files physically removed but NOT from database - %s\n", requested, error->message ? error->message : "<unknown error>");
             save_err = g_strdup_printf("iTunesDB: %s", error->message ? error->message : "<unknown error>");
             g_error_free (error);
             ret = 1;
        }
        else if (wavedb) {
            // only once the tracks are out of the iTunesDB
            char*  err = NULL;
            if (gpod_wavedb_commit(wavedb, &err)) {
                g_printerr("failed to write the WaveformDB - %s\n", err);
                save_err = g_strdup_printf("WaveformDB: %s", err);
            }
            g_free(err);
        }
    }

    char  stats_size[128] = { 0 };
    if (stats.bytes) {
        gpod_bytes_to_human(stats_size, sizeof(stats_size), stats.bytes, true);
    }


    g_print("iPod total tracks=%u  removed %u/%u items %s\n", g_list_length(itdb_playlist_mpl(itdb)->members), ret < 0 ? 0 : removed, requested, stats_size);

    if (gpod_stop) {
        // last, once all is written: for the caller (gpod-signal.h)
        ret = gpod_stopped(progress.done, progress.total, save_err);
    }
    g_free(save_err);


cleanup:
    gpod_wavedb_close(wavedb);
    itdb_device_free(itdev);
    itdb_free (itdb);

    return ret;
}
