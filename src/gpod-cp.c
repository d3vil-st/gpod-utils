/*
 * Copyright (C) 2021-2025 Ray whatdoineed2do @ gmail com
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * based on libgpod/tests/test-cp.cc
 * Copyright (C) 2006, 2009 Christophe Fergeau
 */

#ifdef HAVE_CONFIG_H
#  include <config.h>
#endif
#include "version.h"

#include <sys/file.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <ctype.h>
#include <getopt.h>

#include <glib/gstdio.h>
#include <glib/gdatetime.h>
#include <gpod/itdb.h>

#include "lib/gpod-ffmpeg.h"
#include "lib/gpod-utils.h"
#include "lib/gpod-waveform.h"
#include "lib/gpod-wavedb.h"

struct {
    const char*  itdb_path;
    bool init;
    bool cksum;
    bool  force;
    enum gpod_ff_enc  enc;
    bool enc_fallback;
    enum gpod_ff_transcode_quality  xcode_quality;
    bool  xcode_quality_set;
    bool  sync_meta;
    bool  native_flac;
    bool  xcode_lossless;
    bool  artwork;
    time_t  time_added;
    bool  sanitize;
    bool  replace;
    struct {
      const char*  pl;
      unsigned  limit;
      bool  with_m3u;
    } recent;
    unsigned short  max_threads;
    int  mediatype;
    bool  waveforms;
} opts = {
   .itdb_path =  NULL,
   .init = false,
   .cksum = true,
   .force = false,
   .enc = GPOD_FF_ENC_FDKAAC,
   .enc_fallback = true,
   .xcode_quality = GPOD_FF_XCODE_VBR1,
   .xcode_quality_set = false,
   .sync_meta = true,
   .native_flac = false,
   .xcode_lossless = false,
   .artwork = true,
   .time_added = 0,
   .sanitize = true,
   .replace = true,
   .recent = {
       .pl = NULL,
       .limit = 50,
       .with_m3u = false,
   },
   .max_threads = 1,
   .mediatype = ITDB_MEDIATYPE_AUDIO,
   .waveforms = false,
};

struct {
    uint32_t  music;
    uint32_t  video;
    uint32_t  other;
    size_t    bytes;
    gint64    xcode_time;  // µs, of all the threads

    unsigned  recent_playlists;
    unsigned  recent_tracks;
} stats = { 0 };

struct gpod_replaced {
    char*  title;
    char*  artist;
    char*  album;
    char  path[PATH_MAX];
    char  new_path[PATH_MAX];
};

static void  replaced_destroy(gpointer obj_)
{
    struct gpod_replaced*  r = (struct gpod_replaced*)obj_;
    g_free(r->title);
    g_free(r->artist);
    g_free(r->album);

    g_free(obj_);
}

struct gpod_cp_log_ctx {
    uint32_t  requested;
    uint32_t  N;
    const char* path;
};

// the copy pass, for the ETA: when it started, how many tracks are done
static gint64  cp_start = 0;
static gint  cp_done = 0;

// a track's line, once it is done (one a track), with the pass's ETA
static void  gpod_cp_log(const struct gpod_cp_log_ctx* ctx_, const char* fmt_, ...)
{
    char*  tmp = NULL;

    va_list  args;
    va_start(args, fmt_);
    g_vasprintf(&tmp, fmt_, args);
    va_end(args);

    const size_t  n = strlen(tmp);
    const bool  nl = n && tmp[n-1] == '\n';
    if (nl) {
        tmp[n-1] = '\0';
    }
    char  eta[32];
    gpod_eta(eta, cp_start, (guint)g_atomic_int_add(&cp_done, 1) + 1, ctx_->N);

    g_print("[%3u/%u]  %s -> %s%s%s", ctx_->requested, ctx_->N, ctx_->path, tmp, eta, nl ? "\n" : "");
    g_free(tmp);
}

static bool  _track_key_valid(Itdb_Track* track_)
{
    return track_->title && track_->album && track_->artist &&
           strlen(track_->title) &&
           strlen(track_->album) &&
           strlen(track_->artist);
}

/* 5th gen (video) iPod fw only decodes 16bit lossless; later models cope
 * with 24bit alac
 */
static bool
_lossless_16bit_only(Itdb_IpodGeneration idevice_)
{
    return idevice_ == ITDB_IPOD_GENERATION_VIDEO_1 ||
           idevice_ == ITDB_IPOD_GENERATION_VIDEO_2;
}

/* parse the track info to make sure its a compatible format, if not supported
 * attempt transcode otherwise NULL retruned
 */
static Itdb_Track*
_track(const char* file_, struct gpod_ff_transcode_ctx* xfrm_, uint64_t uuid_, Itdb_IpodGeneration idevice_, time_t time_added_, bool sanitize_, char** err_)
{
    struct gpod_ff_media_info  mi;
    gpod_ff_media_info_init(&mi);
    mi.native_flac = opts.native_flac;
    // re-encoding alac with alac gains nothing
    mi.xcode_lossless = opts.xcode_lossless && opts.enc != GPOD_FF_ENC_ALAC;
    mi.max_lossless_bits = _lossless_16bit_only(idevice_) ? 16 : 0;

    const char*  file = file_;
    if (gpod_ff_scan(&mi, file, idevice_, err_) < 0) {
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

    Itdb_Track*  track = NULL;
    if (!mi.supported_ipod_fmt)
    {
	if (mi.has_audio && !mi.has_video)
	{
	    /* generate a tmp transcoded file name - having this set is also the
	     * indicator a on-the-fly transcoded file
	     */
	    snprintf(xfrm_->path, PATH_MAX, "%s-%u-%" PRIu64 ".%s", xfrm_->tmpprfx, xfrm_->audio_opts.codec_id, uuid_, xfrm_->extn);
	    gpod_tmpfile_add(xfrm_->path);  // until the thread deletes it

	    if (gpod_ff_transcode(&mi, xfrm_, err_) < 0) {
		char err[1024];
		snprintf(err, 1024, "unsupported iPod file type %u bytes %s (%d %d/%d/%d) - %s", mi.file_size, mi.type, mi.audio.codec_id, mi.audio.bitrate, mi.audio.samplerate, mi.audio.channels, *err_ ? *err_ : "");
		if (*err_) {
		    free(*err_);
		}
		*err_ = g_strdup(err);
	    }
	    else {
		file = xfrm_->path;

		// re-scan transcoded file for accurate type/description/file_size/bitrate;
		// restore original metadata, coverart and chapters which the temp file may not have
		struct gpod_ff_meta     saved_meta = mi.meta;
		struct gpod_ff_coverart saved_art  = mi.coverart;
		struct gpod_ff_chapter* saved_chapters = mi.chapters;
		unsigned  saved_num_chapters = mi.num_chapters;
		memset(&mi.meta, 0, sizeof(mi.meta));
		mi.coverart.data = NULL;
		mi.coverart.size = 0;
		mi.chapters = NULL;
		mi.num_chapters = 0;
		gpod_ff_media_info_free(&mi);
		gpod_ff_media_info_init(&mi);
		if (gpod_ff_scan(&mi, file, idevice_, NULL) >= 0) {
		    mi.supported_ipod_fmt = true;
		}
		gpod_ff_meta_free(&mi.meta);
		mi.meta = saved_meta;
		if (saved_art.data) {
		    g_free(mi.coverart.data);
		    mi.coverart = saved_art;
		}
		for (unsigned i=0; i<mi.num_chapters; ++i) {
		    g_free(mi.chapters[i].title);
		}
		g_free(mi.chapters);
		mi.chapters = saved_chapters;
		mi.num_chapters = saved_num_chapters;
	    }
	}
	else
	{
	    if (mi.has_video)
	    {
		char err[1024];
		snprintf(err, 1024, "unsupported iPod video file: %s %ux%u @ %i kb/s, %.3f fps, %i channels @ %i",
                                mi.type, mi.video.width, mi.video.height, mi.video.bitrate/1000, mi.video.fps, mi.audio.channels, mi.audio.bitrate);

		*err_ = g_strdup(err);
	    }
	}
    }

    // couldnt be transcoded ....
    if (!mi.supported_ipod_fmt) {
	return NULL;
    }

    track = gpod_ff_meta_to_track(&mi, time_added_, sanitize_);
    track->mediatype = mi.has_video
        ? (ITDB_MEDIATYPE_MOVIE | (opts.mediatype & ~ITDB_MEDIATYPE_AUDIO))
        : opts.mediatype;

    if (opts.mediatype & (ITDB_MEDIATYPE_AUDIOBOOK | ITDB_MEDIATYPE_PODCAST)) {
        track->remember_playback_position = 1;
        track->skip_when_shuffling = 1;
    }
    if (opts.mediatype & ITDB_MEDIATYPE_PODCAST) {
        track->mark_unplayed = 0x02;
        track->flag4 = 0x01;
        if (track->time_released == 0)
            track->time_released = track->time_added;
        if (track->artist == NULL && track->album != NULL)
            track->artist = g_strdup(track->album);
    }

    if (opts.artwork && mi.coverart.data) {
	itdb_track_set_thumbnails_from_data(track, mi.coverart.data, mi.coverart.size);
    }

    gpod_ff_media_info_free(&mi);

    // needs full path because the track has no itdb structure at this point
    gpod_store_cksum(track, file);
    return track;
}


static bool  _track_exists(const Itdb_Track* track_, const struct gpod_track_fs_hash*  tfsh_, const char* path_)
{
    return gpod_track_fs_hash_contains(tfsh_, track_, path_);
}


/* -G: waveforms go into the iPod's WaveformDB (gpod-wavedb.h), keyed by the
 * tracks' dbids, for music tracks only (gpod_wave_music()).  Those of tracks
 * copied since the last iTunesDB write wait for the write that commits their
 * track (a failed write deletes the copies, so they get none); then the whole
 * WaveformDB is written again.  Open with -G, or when the iPod has one (a
 * replaced track's entry goes).
 */
static struct gpod_wave_stats  wave_stats = { 0 };
static struct gpod_wavedb*  wavedb = NULL;

/* for the stopped: line: an iTunesDB write that failed loses its tracks (their
 * files are deleted), so it stays; the WaveformDB's last write counts
 */
static char*  itdb_err = NULL;
static char*  wave_err = NULL;

// a track's generated waveform
struct gpod_cp_wave {
    const char*  key;  // the source path, for messages
    guint8*  data;
    size_t  n;
};

struct gpod_wave_pending {
    char*  key;
    guint8*  data;
    size_t  n;
    const Itdb_Track*  track;
};
static GSList*  wave_pending = NULL;

static void  _wave_pending_free(gpointer p_)
{
    struct gpod_wave_pending*  p = (struct gpod_wave_pending*)p_;
    g_free(p->key);
    g_free(p->data);
    g_free(p);
}

static void  _wave_pending_add(const struct gpod_cp_wave* w_, const Itdb_Track* track_)
{
    struct gpod_wave_pending*  p = g_new0(struct gpod_wave_pending, 1);
    p->key = g_strdup(w_->key);
    p->data = g_malloc(w_->n);
    memcpy(p->data, w_->data, w_->n);
    p->n = w_->n;
    p->track = track_;
    wave_pending = g_slist_append(wave_pending, p);
}

// a pending track that -r replaced again in the same batch: it is gone
static void  _wave_pending_drop(const Itdb_Track* track_)
{
    for (GSList* i=wave_pending; i; ) {
        struct gpod_wave_pending*  p = (struct gpod_wave_pending*)i->data;
        i = i->next;
        if (p->track == track_) {
            wave_pending = g_slist_remove(wave_pending, p);
            _wave_pending_free(p);
        }
    }
}

// a music track's entry, unless it has one: one there is never replaced
static void  _wave_put(const char* key_, const guint8* data_, size_t n_, const Itdb_Track* track_)
{
    if (!gpod_wave_music(track_->mediatype) || gpod_wavedb_find(wavedb, track_->dbid)) {
        return;
    }
    const int  err = gpod_wavedb_put(wavedb, track_->dbid, data_, n_);
    if (err) {
        gpod_wave_skip(key_, &wave_stats, "write failed: %s", strerror(err));
    }
    else {
        ++wave_stats.written;
    }
}

static void  _wave_commit(bool committed_)
{
    if (wavedb && committed_)
    {
        for (GSList* i=wave_pending; i; i=i->next) {
            struct gpod_wave_pending*  p = (struct gpod_wave_pending*)i->data;
            _wave_put(p->key, p->data, p->n, p->track);
        }

        char*  err = NULL;
        g_free(wave_err);
        wave_err = NULL;
        if (gpod_wavedb_commit(wavedb, &err)) {
            g_print("waveforms: cannot write the WaveformDB: %s\n", err);  // tried again at the next write
            wave_err = g_strdup_printf("WaveformDB: %s", err);
        }
        g_free(err);
    }
    g_slist_free_full(wave_pending, _wave_pending_free);
    wave_pending = NULL;
}

/* writes the itunedb and clears pending list
 * if the itunes write fails, rollback all the files listed in pending
 */
static int  gpod_write_db(Itdb_iTunesDB* itdb, const char* mountpoint, GSList** pending)
{
    GError*  error = NULL;
    itdb_write(itdb, &error);

    bool  ret = true;

    if (error) {
	g_printerr("failed write iPod database, %u files NOT added- %s\n", pending ? g_slist_length(*pending) : 0, error->message ? error->message : "<unknown error>");
	if (itdb_err == NULL) {
	    itdb_err = g_strdup_printf("iTunesDB: %s", error->message ? error->message : "<unknown error>");
	}
	g_error_free(error);
	error = NULL;

	// try to clean up the copied data that will dangle
	GSList*  pi = pending ? *pending : NULL;
	for (; pi; pi = pi->next) {
	    char  rollback[PATH_MAX];
	    sprintf(rollback, "%s%s", mountpoint, pi->data);
	    g_unlink(rollback);
	}

	ret = false;
    }
    _wave_commit(ret);

    if (pending) {
	g_slist_free_full(*pending, g_free);
	*pending = NULL;
    }

    return ret ? 0 : -1;
}

/* -G: a new music track needs a generated waveform; a duplicate only if one
 * of the music copies already on the iPod has none.  Under the copy lock.
 */
static bool  _wave_generate_needed(const struct gpod_track_fs_hash* tfsh_, const Itdb_Track* track_)
{
    GSList*  existing = opts.cksum ? gpod_track_fs_hash_lookup(tfsh_, track_) : NULL;
    if (existing == NULL) {
        return true;
    }
    for (GSList* i=existing; i; i=i->next) {
        const Itdb_Track*  copy = (const Itdb_Track*)i->data;
        if (gpod_wave_music(copy->mediatype) && !gpod_wavedb_find(wavedb, copy->dbid)) {
            return true;
        }
    }
    return false;
}

static int  gpod_cp_track(const struct gpod_cp_log_ctx* lctx_,
                          Itdb_iTunesDB* itdb, Itdb_Playlist* mpl_, Itdb_Track** track_, const char* mountpoint, uint32_t* added_, uint32_t* dupl_,
                          struct gpod_ff_transcode_ctx* xfrm_, const gint64 xcodetime_, const char* path_,
                          GSList** pending_,
                          struct gpod_track_fs_hash*  tfsh_,
                          Itdb_Playlist**  recentpl_,
                          GHashTable* tracks_, GSList** replaced_,
                          const struct gpod_cp_wave* wave_,
                          GError** error_)
{
    Itdb_Track*  track = *track_;
    Itdb_Playlist*  recentpl = *recentpl_;


    const bool  dupl = opts.cksum && _track_exists(track, tfsh_, xfrm_->path[0] ? xfrm_->path : path_);

    if (dupl) {
        gpod_cp_log(lctx_, "{ title='%s' artist='%s' album='%s' ipod_path= *** DUPL %lu *** }\n", track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "", gpod_saved_cksum(track));
        if (wave_->data) {
            // already on the iPod (and committed): the copies without an
            // entry get one, in the WaveformDB at the next write
            for (GSList* i=gpod_track_fs_hash_lookup(tfsh_, track); i; i=i->next) {
                _wave_put(wave_->key, wave_->data, wave_->n, (const Itdb_Track*)i->data);
            }
        }
        itdb_track_free(*track_);
        *track_ = NULL;
	++(*dupl_);
    }
    else
    {
        itdb_track_add(itdb, track, -1);

        itdb_playlist_add_track(mpl_, track, -1);

        if (track->mediatype & ITDB_MEDIATYPE_PODCAST) {
            Itdb_Playlist*  podcasts_pl = itdb_playlist_podcasts(itdb);
            if (podcasts_pl == NULL) {
                podcasts_pl = itdb_playlist_new("Podcasts", false);
                itdb_playlist_set_podcasts(podcasts_pl);
                podcasts_pl->sortorder = ITDB_PSO_RELEASE_DATE;
                itdb_playlist_add(itdb, podcasts_pl, -1);
            }
            itdb_playlist_add_track(podcasts_pl, track, -1);
        }

        bool  ok = itdb_cp_track_to_ipod (track, xfrm_->path[0] ? xfrm_->path : path_, error_);

        if (ok)
        {
            stats.xcode_time += (xfrm_->path[0]) ? xcodetime_ : 0;
            ++(*added_);
            itdb_filename_ipod2fs(track->ipod_path);
            gpod_cp_log(lctx_, "{ title='%s' artist='%s' album='%s' coverart=%s ipod_path='%s' }\n", track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "", itdb_track_has_thumbnails(track) ? "yes" : "no", track->ipod_path);

            *pending_ = g_slist_append(*pending_, g_strdup(track->ipod_path));
            if (wave_->data) {
                _wave_pending_add(wave_, track);
            }

            switch (track->mediatype) {
                case ITDB_MEDIATYPE_AUDIO:  ++stats.music;  break;
                case ITDB_MEDIATYPE_MOVIE:  ++stats.video;  break;
                default: ++stats.other;
            }
            stats.bytes += track->size;

            // req'd to add to playlist
            if (opts.recent.pl && recentpl == NULL)
            {
                recentpl = itdb_playlist_by_name(itdb, (gchar*)opts.recent.pl);
                if (recentpl == NULL) {
                    recentpl = itdb_playlist_new(opts.recent.pl, false);
                    itdb_playlist_add(itdb, recentpl, -1);
                }
            }

            if (recentpl)
            {
                // always add at the top of playlist and drop off any tracks past imposed limit
                itdb_playlist_add_track(recentpl, track, 0);
                if (g_list_length(recentpl->members) > opts.recent.limit)
                {
                    int  plcnt = 0;
                    for (GList* plelem=recentpl->members; plelem; plelem=plelem->next) {
                        if (plcnt++ >= opts.recent.limit) {
                            itdb_playlist_remove_track(recentpl, (Itdb_Track*)plelem->data);
                        }
                    }
                }
            }

            // replace any prev version of track
            if (opts.replace && _track_key_valid(track))
            {
                GSList*  existing_trks = (GSList*)g_hash_table_lookup(tracks_, track);
                g_hash_table_replace(tracks_, track, NULL);
                for (GSList* j=existing_trks; j; j=j->next)
                {
                    Itdb_Track*  existing_trk = (Itdb_Track*)j->data;

                    // remove existing from all playlists, from the device and upd the tre
                    for (GList* i = itdb->playlists; i!=NULL; i=i->next) {
                        Itdb_Playlist*  playlist = (Itdb_Playlist *)i->data;
                        itdb_playlist_remove_track(playlist, existing_trk);
                    }
                    itdb_playlist_remove_track(itdb_playlist_mpl(existing_trk->itdb), existing_trk);

                    char  path[PATH_MAX] = { 0 };
                    sprintf(path, "%s/%s", itdb_get_mountpoint(itdb), existing_trk->ipod_path);
                    g_unlink(path);
                    _wave_pending_drop(existing_trk);
                    if (wavedb && gpod_wavedb_drop(wavedb, existing_trk->dbid)) {
                        ++wave_stats.deleted;
                    }

                    struct gpod_replaced*  replaced = (struct gpod_replaced*)g_malloc0(sizeof(struct gpod_replaced));
                    replaced->title = g_strdup(existing_trk->title);
                    replaced->artist = g_strdup(existing_trk->artist);
                    replaced->album = g_strdup(existing_trk->album);
                    strncpy(replaced->path, existing_trk->ipod_path, PATH_MAX);
                    strncpy(replaced->new_path, track->ipod_path, PATH_MAX);

                    // the checksum table must not keep the freed track
                    gpod_track_fs_hash_remove(tfsh_, existing_trk);
                    itdb_track_remove(existing_trk);

                    *(replaced_) = g_slist_append(*(replaced_), (gpointer)replaced);
                }
                g_slist_free(existing_trks);
            }

            if ((*added_)%10 == 0) {
                // force a upd of the db and clear down pending list
                if (gpod_write_db(itdb, mountpoint, pending_) < 0) {
                    return -1;
                }
            }
        }
        else {
            gpod_cp_log(lctx_, "{ title='%s' artist='%s' album='%s' ipod_path=N/A } %s\n", track->title ? track->title : "", track->artist ? track->artist : "", track->album ? track->album : "", (*error_)->message ? (*error_)->message : "<unknown err>");
            // track may also be on the Podcasts playlist; itdb_track_remove()
            // frees the track without cleaning playlist refs
            for (GList* i = itdb->playlists; i!=NULL; i=i->next) {
                itdb_playlist_remove_track((Itdb_Playlist*)i->data, track);
            }
            itdb_track_remove(track);
        }
    }

    if (xfrm_->path[0]) {
        g_unlink(xfrm_->path);
        gpod_tmpfile_remove(xfrm_->path);
        xfrm_->path[0] = '\0';
    }
    return 0;
}

struct gpod_cp_pool_args {
    unsigned  fatal;
    GMutex  cp_lck;

    Itdb_iTunesDB* itdb;
    Itdb_Playlist* mpl;
    const char* mountpoint;
    GSList** pending;
    struct gpod_track_fs_hash*  tfsh;
    Itdb_Playlist*  recentpl;

    time_t  time_added;
    uint32_t*  added;
    GSList**  replaced;
    uint32_t*  dupl;

    GSList**  failed;
    GMutex  failed_lck;
    const Itdb_IpodInfo* ipodinfo;
    GHashTable*  tracks;
};

struct gpod_cp_pool_args*  gpod_cp_pa_init(
        Itdb_iTunesDB* itdb_, Itdb_Playlist* mpl_, const char* mountpoint_,
        const Itdb_IpodInfo* ipodinfo_, time_t time_added_, uint32_t* added_, GSList** failed_, GHashTable* tracks_, GSList** replaced_, uint32_t* dupl_,
        GSList** pending_,
        struct gpod_track_fs_hash*  tfsh_,
        Itdb_Playlist*  recentpl_)
{
    struct gpod_cp_pool_args*  args = (struct gpod_cp_pool_args*)g_malloc0(sizeof(struct gpod_cp_pool_args));

    args->itdb = itdb_;
    args->mpl = mpl_;
    args->mountpoint = mountpoint_;
    args->pending = pending_;
    args->tfsh = tfsh_;
    args->recentpl = recentpl_;

    args->ipodinfo = ipodinfo_;
    args->tracks = tracks_;

    args->time_added = time_added_;
    args->added = added_;
    args->failed = failed_;
    args->replaced = replaced_;
    args->dupl = dupl_;

    g_mutex_init(&args->failed_lck);
    g_mutex_init(&args->cp_lck);

    return args;
}

void  gpod_cp_pa_free(struct gpod_cp_pool_args*  args_)
{
    g_mutex_clear(&args_->failed_lck);
    g_mutex_clear(&args_->cp_lck);
    g_free(args_);
}

struct gpod_cp_thread_args {
    char*     path;
    unsigned  N;
    uint32_t  requested;
};

struct gpod_cp_thread_args*  gpod_cp_ta_init(
        const char* path_, unsigned N_, uint32_t requested_)
{
    struct gpod_cp_thread_args*  args = (struct gpod_cp_thread_args*)g_malloc0(sizeof(struct gpod_cp_thread_args));

    args->path = g_strdup(path_);
    args->N = N_;
    args->requested = requested_;

    return args;
}

void gpod_cp_ta_free(struct gpod_cp_thread_args* obj_)
{
    g_free(obj_->path);
    g_free(obj_);
}

void gpod_cp_thread(gpointer args_, gpointer pool_args_)
{
    struct gpod_cp_thread_args*  args = (struct gpod_cp_thread_args*)args_;
    struct gpod_cp_pool_args*  pargs = (struct gpod_cp_pool_args*)pool_args_;

    GError *error = NULL;
    char*  err = NULL;
    Itdb_Track*  track = NULL;
    struct gpod_ff_transcode_ctx  xfrm;
    xfrm.path[0] = '\0';

    const struct gpod_cp_log_ctx  lctx = {
      args->requested, args->N, args->path
    };
    struct timeval  tv = { 0 };
    uint64_t  uuid = -1;
    gint64  then, now;

    if (gpod_stop) {
        goto thread_cleanup;
    }

    if (!g_file_test(args->path, G_FILE_TEST_EXISTS)) {
        gpod_cp_log(&lctx, "{ } No such file or directory\n");
        goto thread_cleanup;
    }

    gpod_ff_transcode_ctx_init(&xfrm, opts.enc, opts.xcode_quality, opts.sync_meta);
    if (_lossless_16bit_only(pargs->ipodinfo->ipod_generation)) {
        // otherwise >16bit input keeps its depth (s32p) and the 5th gen can't play it
        xfrm.audio_opts.max_bits = 16;
    }

    g_mutex_lock(&pargs->cp_lck);
    gettimeofday(&tv, NULL);
    g_mutex_unlock(&pargs->cp_lck);
    uuid = tv.tv_sec * 1000000 + tv.tv_usec;

    then = g_get_monotonic_time();
    if ( (track = _track(args->path, &xfrm, uuid, pargs->ipodinfo->ipod_generation, pargs->time_added, opts.sanitize, &err)) == NULL) {
        gpod_cp_log(&lctx, "{ } track err - %s\n", err ? err : "<>");
        g_free(err);
        err = NULL;

        g_mutex_lock(&pargs->failed_lck);
        *(pargs->failed) = g_slist_append(*(pargs->failed), (gpointer)g_strdup(args->path));
        g_mutex_unlock(&pargs->failed_lck);
    }
    else
    {
        // a track in hand is finished, even once stopping
        now = g_get_monotonic_time();

        struct gpod_cp_wave  wave = { args->path, NULL, 0 };
        if (opts.waveforms && gpod_wave_music(track->mediatype))
        {
            g_mutex_lock(&pargs->cp_lck);
            const bool  generate = _wave_generate_needed(pargs->tfsh, track);
            g_mutex_unlock(&pargs->cp_lck);

            // the decode is the slow part: it runs alongside the other tracks
            if (generate) {
                char*  werr = NULL;
                if (gpod_ff_waveform(args->path, &wave.data, &wave.n, &werr) < 0) {
                    g_mutex_lock(&pargs->cp_lck);
                    gpod_wave_skip(args->path, &wave_stats, "cannot generate: %s", werr ? werr : "<unknown error>");
                    g_mutex_unlock(&pargs->cp_lck);
                }
                g_free(werr);
            }
        }

        g_mutex_lock(&pargs->cp_lck);
        if (gpod_cp_track(&lctx,
                          pargs->itdb, pargs->mpl, &track, pargs->mountpoint, pargs->added, pargs->dupl,
                          &xfrm, now-then, args->path, pargs->pending, pargs->tfsh, &pargs->recentpl,
                          pargs->tracks, pargs->replaced, &wave,
                          &error) < 0) {
            ++(pargs->fatal);
        }

        g_mutex_unlock(&pargs->cp_lck);
        g_free(wave.data);
    }

thread_cleanup:
    // a transcode that failed, or a track not copied
    if (xfrm.path[0]) {
        g_unlink(xfrm.path);
        gpod_tmpfile_remove(xfrm.path);
    }
    if (error) {
        g_error_free(error);
        error = NULL;
    }
    gpod_cp_ta_free(args);
}


#define GPOD_CP_LOCKFILE  "/tmp/.gpod-cp.pid"
static int  gpod_lockfd;
int  gpod_cp_init()
{
    /* a signal stops taking new tracks; those in hand are copied, the iTunesDB
     * and WaveformDB written (gpod-signal.h)
     */
    gpod_signals_init(true);


    // this is a cheap attempt to stop multiple updates potentially killing your iTunesDB
    if (access(GPOD_CP_LOCKFILE, F_OK) == 0) {
        return -EEXIST;
    }

    if ( (gpod_lockfd=open(GPOD_CP_LOCKFILE, O_CREAT|O_TRUNC|O_WRONLY, 0660)) < 0 &&
         flock(gpod_lockfd, LOCK_EX) < 0)
    {
        return -errno;
    }
    // a second signal, ending the process, doesn't leave it behind
    gpod_tmpfile_add(GPOD_CP_LOCKFILE);
    char  buf[16];
    sprintf(buf, "%u\n", getpid());
    write(gpod_lockfd, buf, strlen(buf));
    return 0;
}

void  gpod_cp_destroy()
{
    flock(gpod_lockfd, LOCK_UN);
    close(gpod_lockfd);
    unlink(GPOD_CP_LOCKFILE);
    gpod_tmpfile_remove(GPOD_CP_LOCKFILE);
}


static const char* _avversion_to_string(char* buf_, size_t bufsz_, unsigned ver_)
{
    snprintf(buf_, bufsz_, "%d.%d.%d",
	     AV_VERSION_MAJOR(ver_),
	     AV_VERSION_MINOR(ver_),
	     AV_VERSION_MICRO(ver_));
    return buf_;
}

/* requested encoder unavailable: prefer ffmpeg's native aac (fully featured
 * since ffmpeg 9.1) over mp3; native aac is driven at a fixed bitrate unless
 * the user asked for a specific quality
 */
static void  _enc_fallback()
{
    if (gpod_ff_enc_supported(GPOD_FF_ENC_AAC)->supported) {
        opts.enc = GPOD_FF_ENC_AAC;
        if (!opts.xcode_quality_set) {
            opts.xcode_quality = GPOD_FF_XCODE_CBR256;
        }
    }
    else {
        opts.enc = GPOD_FF_ENC_MP3;
    }
}

void  _usage(const char* argv0_)
{
    char *basename = g_path_get_basename(argv0_);
    const struct gpod_ff_enc_support*  enc_sup = NULL;
    struct gpod_ff_enc_support  enc[GPOD_FF_ENC_MAX] = { 0 };

    unsigned  encbuf_sz = 0;
    unsigned  encbuflibavc_sz = 0;
    enc_sup = gpod_ff_encoders;
    unsigned  i = 0;
    while (enc_sup->name)
    {
	if (enc_sup->supported) {
	    encbuf_sz += strlen(enc_sup->name)+1;
	    encbuflibavc_sz += strlen(enc_sup->enc_name)+1;

	    memcpy(&enc[i++], enc_sup, sizeof(struct gpod_ff_enc_support));
	}
        ++enc_sup;
    }

    char*  encoders = (char*)malloc(sizeof(char)*(encbuf_sz+1));
    char*  encoders_libavc = (char*)malloc(sizeof(char)*(encbuflibavc_sz+1));
    *encoders = '\0';
    *encoders_libavc = '\0';

    // this only contains the supported/compile time available libav codecs
    enc_sup = enc;
    while (enc_sup->name)
    {
	strcat(encoders, enc_sup->name);
	strcat(encoders_libavc, enc_sup->enc_name);
        ++enc_sup;
	if (enc_sup->name) {
	    strcat(encoders, "|");
	    strcat(encoders_libavc, "|");
	}
    }


    char buf0[12];
    char buf1[12];
    char buf2[12];
    char buf3[12];
    char buf4[12];
    g_print ("%s: %s-%s\n", basename, GIT_TAG, GIT_COMMIT);
    g_print ("  ffmpeg %s:\n"
	     "    libavutil:     %11s  (%s)\n"
	     "    libavcodec:    %11s  (%s)\n"
	     "    libavformat:   %11s  (%s)\n"
	     "    libswresample: %11s  (%s)\n"
	     "    libswscale:    %11s  (%s)\n",
	       av_version_info(),
	       _avversion_to_string(buf0, sizeof(buf0)-1, avutil_version()),     AV_STRINGIFY(LIBAVUTIL_VERSION),
	       _avversion_to_string(buf1, sizeof(buf1)-1, avcodec_version()),    AV_STRINGIFY(LIBAVCODEC_VERSION),
	       _avversion_to_string(buf2, sizeof(buf2)-1, avformat_version()),   AV_STRINGIFY(LIBAVFORMAT_VERSION),
	       _avversion_to_string(buf3, sizeof(buf3)-1, swresample_version()), AV_STRINGIFY(LIBSWRESAMPLE_VERSION),
	       _avversion_to_string(buf4, sizeof(buf4)-1, swscale_version()),    AV_STRINGIFY(LIBSWSCALE_VERSION));

    g_print ("  encoders:\n");
    const struct gpod_ff_enc_support*  p = gpod_ff_encoders;
    while (p->name) {
        g_print("    %-11s  %s\n", p->name, p->supported ? "yes":"no");
        ++p;
    }

    GSList*  supported = gpod_supported();
    g_print("  devices:\n", g_slist_length(supported));
    for (GSList* s=supported; s; s=s->next) {
        g_print("    %s\n", (const char*)s->data);
    }
    g_slist_free(supported);

    g_print ("usage: %s  [OPTIONS] <file|directory> [<file|directory> ...]\n"
	     "\n"
             "    adds specified files to iPod/iTunesDB\n"
             "    Will automatically transcode unsupported audio (flac,wav etc) to .m4a\n"
             "\n"
	     "  iPod\n"
             "    -M  --mount-point              <iPod dir>               location of iPod data, as directory mount point\n"
             "                                                            default: $IPOD_MOUNT_POINT, else /run/media/$USER/IPOD\n"
             "    -I  --init                                              initialise a 'fake' iPod, useful for using gpod-utils to manage a USB device for music - requires -M\n"
	     "    -T  --threads                  <max threads>            number of threads for xcoding/copying - default: #system vCPUs\n"
	     "\n"
             "    -c  --disable-tracks-checksum-validate                  disable generate checksum validation of each file in iTunesDB\n"
             "                                                            comparison to prevent duplicate\n"
	     "    -S  --disable-tracks-sanitize                           disable text sanitization; chars like ’ to '\n"
	     "    -r  --tracks-replace           <Y|N>                    replace existing track of same title/album/artist - default: Y\n"
	     "    -m  --tracks-media-type        <media type>             podcast|audiobook (audio/video determined automatically)\n"
	     "    -t  --tracks-time-added        <time added>             spoof 'added' time to specified date in ISO8601\n"
	     "    -a  --disable-artwork                                   disable sync'ing artwork from audio file to iPod\n"
	     "    -G  --waveforms-generate                                make a seek bar waveform from the audio (its loudness) for each music\n"
	     "                                                            track (not podcasts, audiobooks, videos...), into the iPod's\n"
	     "                                                            WaveformDB (iPod_Control/Waveforms/WaveformDB, v2); never\n"
	     "                                                            replaces one already there\n"
	     "\n"
	     "  Encoding (forced xcode of iPod unsupported formats)\n"
	     "    -e  --encoder                  <%s>           transcode via ffmpeg/libavcodec <%s> - default: %s\n"
	     "    -E  --disable-encoder-fallback                          disable encoder fallback (aac-ffmpeg, then mp3)\n"
	     "    -q  --encoder-quality          <0-9>                    VBR level (ffmpeg -q:a 0-9)\n"
	     "                                   <128,160,192,256,320>    CBR 128..320k (not applicable for alac)\n"
	     "    -d  --encoder-metadata-sync    <Y|N>                    sync metadata - default: Y\n"
	     "    -L  --native-formats                                    copy flac, ogg vorbis and ogg opus as is without xcode (like alac), for iPod fw\n"
	     "                                                            that plays them (--native-flac is the same)\n"
	     "    -X  --transcode-lossless                                transcode iPod supported lossless (alac, -L flac) with the encoder too\n"
	     "\n"
	     "  Playlist\n"
	     "    -P  --playlist-name            <name>                   generate specific 'recently added' playlist - if not specified, default 'Recent' playlists are generated\n"
	     "    -3  --playlist-with-m3u                                 generate optional m3u equivalent playlist\n"
	     "    -n  --playlist-limit           <limit>                  recently added' pl limit - 0 to disable Recent playlists generation\n"
	     "\n"
	     "  Signals\n"
	     "    SIGINT/SIGTERM/SIGHUP: no new tracks are taken, those in hand (copies, transcodes) are finished and\n"
	     "    written with the iTunesDB and WaveformDB, then a last line 'stopped: interrupted by signal, <done> of\n"
	     "    <total> done, saved' and exit status 130; a second signal quits at once.  An iPod mounted read-only:\n"
	     "    exit status 1, before any work\n"
             "\n"
             ,basename, encoders, encoders_libavc, gpod_ff_enc_supported(opts.enc)->name);
    g_free (basename);
    free(encoders);
    free(encoders_libavc);
    exit(-1);
}


int main (int argc, char *argv[])
{
    GError *error = NULL;
    Itdb_iTunesDB*  itdb = NULL;
    Itdb_Device*  itdev = NULL;
    int  ret = 0;

    opts.max_threads = sysconf(_SC_NPROCESSORS_ONLN);

    // no_argument = 0, required_argument = 1, optional_argument = 2 (has arg)
    const struct option  long_opts[] = {
	{"mount-point", 		1, 0, 'M' },
	{"force-unsupported",		0, 0, 'F' },
	{"threads", 			1, 0, 'T' },
        {"init",         		0, 0, 'I' },

	{"disable-tracks-checksum-validate", 0, 0, 'c' },
	{"disable-tracks-sanitize",	2, 0, 'S' },
	{"tracks-replace",		2, 0, 'r' },
	{"tracks-media-type", 		1, 0, 'm' },
	{"tracks-time-added", 		1, 0, 't' },
	{"disable-artwork", 		0, 0, 'a' },
	{"waveforms-generate", 		0, 0, 'G' },

	{"encoder", 			1, 0, 'e' },
	{"disable-encoder-fallback", 	0, 0, 'E' },
	{"encoder-quality", 		1, 0, 'q' },
	{"encoder-metadata-sync", 	2, 0, 'd' },
	{"native-formats", 		0, 0, 'L' },
	{"native-flac", 		0, 0, 'L' },
	{"transcode-lossless", 		0, 0, 'X' },

	{"playlist-name", 		1, 0, 'P' },
	{"playlist-limit", 		1, 0, 'n' },
        {"playlist-with-m3u", 		2, 0, '3' },

	{"supported", 			0, 0, 's' },
	{"help", 			0, 0, 'h' },
        {"version", 			0, 0, 'v' },

	{0, 0, 0,  0 }
    };
    char  opt_args[1+ sizeof(long_opts)*3] = { 0 };
    {
	char*  og = opt_args;
	const struct option* op = long_opts;
	while (op->name) {
	    *og++ = op->val;
	    if (op->has_arg != no_argument) {
                if (op->has_arg == optional_argument) {
                    *og++ = ':';
                }
		*og++ = ':';
	    }
	    ++op;
	}
    }

    gpod_ff_init();
    if (!gpod_ff_enc_supported(opts.enc)->supported) {
        _enc_fallback();
    }


    int  c;
    while ( (c=getopt_long(argc, argv, opt_args, long_opts, NULL)) != -1)
    {
        switch (c) {
            case 'M':  opts.itdb_path = optarg;  break;
            case 'I':  opts.init = true;  break;
            case 'c':  opts.cksum = false;  break;
            case 'F':  opts.force = true;  break;

	    case 'E':
		opts.enc_fallback = false;
		break;

	    case 'd':
	    {
		opts.sync_meta = true;
		if (optarg) {
		    if      (toupper(optarg[0]) == 'Y')  opts.sync_meta = true;
		    else if (toupper(optarg[0]) == 'N')  opts.sync_meta = false;
		}
	    } break;

	    case 'a':
	        opts.artwork = false;
		break;

	    case 'L':
	        opts.native_flac = true;
		break;

	    case 'X':
	        opts.xcode_lossless = true;
		break;

            case 'e':
	    {
		const struct gpod_ff_enc_support*  p = gpod_ff_encoders;
		while (p->name) {
		    if (strcasecmp(optarg, p->name) == 0) {
			opts.enc = p->enc;
			break;
		    }
		    ++p;
		}

		if (p->name == NULL) {
		    // user requested some unknown encoder
		    opts.enc = GPOD_FF_ENC_MAX;
		}
		else
		{
		    switch (opts.enc) {
		        case GPOD_FF_ENC_ALAC:
			    opts.xcode_quality = GPOD_FF_XCODE_MAX;
			    break;

			case GPOD_FF_ENC_AAC:
			    opts.xcode_quality = GPOD_FF_XCODE_CBR256;
			    break;

			default:
			    break;
		    }
		}
            } break;

	    case 'q':
	    {
		const char*  arg = optarg;
		while (*arg && *arg >= 'A' && *arg <= 'z') {
		    ++arg;
		}
		const unsigned  q = *arg ? (unsigned)atol(arg) : 0;

		// a bare number is a VBR level, as documented in the usage
		if (arg == optarg || strncasecmp(optarg, "vbr", 3) == 0) {
		    if (q <= GPOD_FF_XCODE_VBR_MAX) {
			opts.xcode_quality = (enum gpod_ff_transcode_quality)q;
			opts.xcode_quality_set = true;
		    }
		}

		if (strncasecmp(optarg, "cbr", 3) == 0) {
		    switch (q) {
			case 96:   opts.xcode_quality = GPOD_FF_XCODE_CBR96  ; break;
			case 128:  opts.xcode_quality = GPOD_FF_XCODE_CBR128 ; break;
			case 160:  opts.xcode_quality = GPOD_FF_XCODE_CBR160 ; break;
			case 192:  opts.xcode_quality = GPOD_FF_XCODE_CBR192 ; break;
			case 256:  opts.xcode_quality = GPOD_FF_XCODE_CBR256 ; break;
			case 320:  opts.xcode_quality = GPOD_FF_XCODE_CBR320 ; break;

		        default:
			   ; // noop
		    }
		    opts.xcode_quality_set = opts.xcode_quality > GPOD_FF_XCODE_VBR_MAX;
		}
	    } break;

            case 'G':  opts.waveforms = true;  break;
            case 'P':  opts.recent.pl = optarg;  break;
            case 'n':  opts.recent.limit = atoi(optarg);  break;

            case 'm':
	    {
		struct mediatype_map {
		    const char*  type;
		    const Itdb_Mediatype  mapping;
		};
		static const struct  mediatype_map  mtmap [] = {
		    { "audiobook", ITDB_MEDIATYPE_AUDIOBOOK },
		    { "podcast",   ITDB_MEDIATYPE_PODCAST   },
		    { "audio",     ITDB_MEDIATYPE_AUDIO     },
		    { NULL,        ITDB_MEDIATYPE_AUDIO     }
		};

		const struct mediatype_map*  p = mtmap;
		while (p->type)
		{
		    if (strcmp(optarg, p->type) == 0) {
			opts.mediatype = p->mapping;
		    }
		    ++p;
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

            case 't':
	    {
		GDateTime*  dt;
		if ( (dt = g_date_time_new_from_iso8601(optarg, NULL)) ) {
		    opts.time_added = (time_t)g_date_time_to_unix(dt);
		    g_date_time_unref(dt);
		}
		else {
		    opts.time_added = -1;
		}
	    } break;
            case 'T':
            {
                unsigned short  req_max_threads = (unsigned short)atoi(optarg);
                if (req_max_threads > opts.max_threads*2) {
                    req_max_threads = opts.max_threads*2;
                }
                opts.max_threads = req_max_threads;
            } break;

            case 'r':
            {
		opts.replace = true;
		if (optarg) {
		    if      (toupper(optarg[0]) == 'Y')  opts.replace = true;
		    else if (toupper(optarg[0]) == 'N')  opts.replace = false;
		    else opts.replace = atoi(optarg) == 1;
		}
            } break;

            case '3': {
                opts.recent.with_m3u = true;
                if (optarg) {
                    if      (toupper(optarg[0]) == 'Y')  opts.recent.with_m3u = true;
                    else if (toupper(optarg[0]) == 'N')  opts.recent.with_m3u = false;
                    else opts.recent.with_m3u = atoi(optarg) == 1;
                }
                break;
            }

            case 's':
            case 'v':
            case 'h':
            default:
                _usage(argv[0]);
        }
    }

    char  mountpoint[PATH_MAX] = { 0 };
    const bool  mpt_given = opts.itdb_path != NULL;
    if (opts.itdb_path == NULL) {
	opts.itdb_path = gpod_default_mountpoint(mountpoint, sizeof(mountpoint));
    }

    // before any work: on an iPod mounted read-only every write would fail
    if (opts.itdb_path && !gpod_writable("gpod-cp", opts.itdb_path)) {
        return 1;
    }

    if (mpt_given)
    {
        if (opts.init)
        {
            // check that its not already initialised
            sprintf (mountpoint, "%s/%s", opts.itdb_path, "iPod_Control/iTunes/iTunesDB");
            if (g_file_test(mountpoint, G_FILE_TEST_EXISTS)) {
                g_printerr("gpod-utils device already initialised under '%s'\n", mountpoint);
                return -1;
            }
            mountpoint[0] = '\0';

            /* The model written to SysInfo: a real iPod's own, as libgpod
             * reads it from SysInfoExtended (by serial) or an existing
             * SysInfo; a plain USB device with neither is a 'fake' 5th gen
             * (MA446). Writing MA446 on a real iPod made libgpod take an
             * iPod classic for a 5th gen wherever it goes by SysInfo.
             */
            gchar*  model = g_strdup("MA446");
            Itdb_Device*  device = itdb_device_new();
            itdb_device_set_mountpoint(device, opts.itdb_path);
            const Itdb_IpodInfo*  info = itdb_device_get_ipod_info(device);
            if (info && info->model_number &&
                info->ipod_model != ITDB_IPOD_MODEL_INVALID && info->ipod_model != ITDB_IPOD_MODEL_UNKNOWN) {
                g_free(model);
                model = g_strdup_printf("M%s", info->model_number);
            }
            itdb_device_free(device);

            g_print("initialising gpod-utils device '%s' (model %s)\n", opts.itdb_path, model);
            const bool  initok = itdb_init_ipod (opts.itdb_path, model, "gpod-utils device", &error);
            g_free(model);
            if (!initok) {
                g_printerr("failed to initialise %s - %s\n", opts.itdb_path, error->message ? error->message : "<unknown>");
                g_error_free(error);
                return -1;
            }

            if ( !(optind < argc) ) {
                // no other work to do
                return 0;
            }
        }

    }

    if (opts.itdb_path == NULL || opts.enc == GPOD_FF_ENC_MAX || opts.time_added == -1) {
        _usage(argv[0]);
    }

    if ( !(optind < argc) ) {
        g_printerr("no inputs\n");
        _usage(argv[0]);
    }


    gpod_setlocale();

    if (g_file_test(opts.itdb_path, G_FILE_TEST_IS_DIR)) {
        itdb = itdb_parse (opts.itdb_path, &error);
	itdev = itdb_device_new();
        itdb_device_set_mountpoint(itdev, opts.itdb_path);
        strcpy(mountpoint, opts.itdb_path);
    }

    {
	int  len = strlen(mountpoint);
	if (mountpoint[len-1] == '/') {
	    mountpoint[len-1] = '\0';
	}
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

    // everything is ok, writes/updates can start so lock
    if ( (ret = gpod_cp_init()) < 0) {
        g_printerr("unable to obtain process lock on %s (%s) - exitting to avoid concurrent iTunesDB update\n", GPOD_CP_LOCKFILE, strerror(-ret));
        return 2;
    }


    if (opts.waveforms || gpod_wavedb_exists(mountpoint)) {
        char*  warn = NULL;
        wavedb = gpod_wavedb_open(mountpoint, &warn);
        if (warn) {
            g_print("waveforms: %s, starting a new WaveformDB\n", warn);
            g_free(warn);
        }
    }

    Itdb_Playlist*  mpl = itdb_playlist_mpl(itdb);

    uint32_t  added = 0;
    uint32_t  requested = 0;
    uint32_t  dupl = 0;

    GSList*  files = NULL;
    GSList*  failed = NULL;
    GSList*  replaced = NULL;
    int  i = optind;
    while (i < argc) {
	const char*  what = argv[i++];
	int  arglen =  strlen(what);

	if (what[arglen-1] == '/') {
	    --arglen;
	}

	if (strncmp(what, mountpoint, arglen) == 0) {
	    g_printerr("source includes ipod mount point, %s - ignoring\n", mountpoint);
	    continue;
	}
        gpod_walk_dir(what, &files);
    }
    const uint32_t  N = g_slist_length(files);


    GSList*  pending = NULL;
    const Itdb_IpodInfo*  ipodinfo = itdb_device_get_ipod_info(itdev);

#define SUPPORT_DEVICE  1 << 1
#define SUPPORT_FORCED  1 << 2

    const unsigned  support = gpod_write_supported(ipodinfo) ?
                                SUPPORT_DEVICE : 0 | opts.force ? SUPPORT_FORCED : 0;

    const char*  extra = "";
    if (support & SUPPORT_DEVICE) {
	// noop
    }
    else if (support & SUPPORT_FORCED) {
	extra = " - FORCED support for device";
    }
    else {
	extra = " - UNSUPPORTED device";
	ret = -1;
    }

    const uint32_t  current = g_list_length(mpl->members);
    g_print("copying %u tracks to iPod %s %s, currently %u tracks%s\n", N,
		itdb_info_get_ipod_generation_string(ipodinfo->ipod_generation),
		ipodinfo->model_number,
		current, extra);

    /* validate that the requested xcode encoder is supported; we expect that
     * mp3 is supported!
     */
    if (!gpod_ff_enc_supported(opts.enc)->supported)
    {
	if (opts.enc_fallback) {
	    _enc_fallback();
	    g_printf("requested transcoding NOT available, falling back to %s encoding\n", gpod_ff_enc_supported(opts.enc)->name);
	}
	else {
	    opts.enc = GPOD_FF_ENC_MAX;
	    g_printf("requested transcoding NOT available, tracks requiring transcoding will fail\n");
	}
    }

    gint64  then = g_get_monotonic_time();

    struct gpod_track_fs_hash  tfsh = { 0 };
    if (opts.cksum && (support & (SUPPORT_DEVICE|SUPPORT_FORCED) )) {
	g_printf("generating internal cksums...\n");
        gpod_track_fs_hash_init(&tfsh, itdb);
    }

    // wrap this here since the fs_hash can take a long time
    if (!gpod_stop)
    {
	GHashTable*  tracks = gpod_track_htbl_create(itdb);

	Itdb_Playlist*  recentpl = NULL;

	// create thread pool and throw all tasks (direct cp and xcode)
	struct gpod_cp_pool_args*  pool_args = gpod_cp_pa_init(itdb, mpl, mountpoint,
							       ipodinfo, opts.time_added, &added, &failed, tracks, &replaced, &dupl,
							       &pending, &tfsh, recentpl);

	GThreadPool*  tp = g_thread_pool_new((GFunc)gpod_cp_thread, (gpointer)pool_args,
					     opts.max_threads,
					     TRUE, NULL);

	g_print("processing %u tracks over %u threads\n", N, opts.max_threads);

	then = g_get_monotonic_time();
	cp_start = then;
	GSList*  p = files;
	while (p && !gpod_stop && (support & (SUPPORT_DEVICE|SUPPORT_FORCED)) )
	{
	    ++requested;
	    const char*  path = (const char*)(p->data);
	    p = p->next;

	    struct gpod_cp_thread_args*  args = gpod_cp_ta_init(path, N, requested);
	    g_thread_pool_push(tp, (void*)args, NULL);
	}

	// wait for all tasks
	g_thread_pool_free(tp, FALSE, TRUE);
	gpod_cp_pa_free(pool_args);
	pool_args = NULL;
	tp = NULL;

	if (opts.cksum) {
	    gpod_track_fs_hash_destroy(&tfsh);
	}

	if (failed)
	{
	    g_print("failed tracks:\n");
	    for (p=failed; p!=NULL; p=p->next) {
		g_print("  %s\n", p->data);
	    }
	    g_slist_free_full(failed, g_free);
	    failed = NULL;
	}
	g_slist_free_full(files, g_free);
	files = NULL;

	if (replaced)
	{
	    g_print("replaced tracks:\n");
	    for (p=replaced; p!=NULL; p=p->next)
	    {
		struct gpod_replaced*  r = (struct gpod_replaced*)p->data;
		g_print("  %s => %s { title='%s' artist='%s' album='%s' }\n", r->path, r->new_path, r->title, r->artist, r->album);
	    }

	    g_slist_free_full(replaced, replaced_destroy);
	    replaced = NULL;
	}

	if (tracks) {
	    gpod_track_htbl_destroy(tracks);
	    tracks = NULL;
	}
    }

    if (added) {
	if (opts.recent.pl == NULL &&  opts.recent.limit > 0) {
	    g_print("generating Recent playlists%s...\n", opts.recent.with_m3u ? " (including m3u)" : "");
	    gpod_playlist_recent(&stats.recent_playlists, &stats.recent_tracks,
		    itdb, opts.recent.limit, time(NULL), opts.recent.with_m3u);
	}

	const unsigned  spl_updated = gpod_spl_refresh(itdb);
	if (spl_updated) {
	    g_print("re-evaluated smart playlists, %u updated\n", spl_updated);
	}

        g_print("sync'ing iPod ...\n");  // even though we may have nothing left...
    }

    if (pending && g_slist_length(pending)) {
	ret = gpod_write_db(itdb, mountpoint, &pending);
    }
    else if (gpod_stop && added == 0) {
	// stopped before any track was added: the iTunesDB is as it was
	_wave_commit(true);
    }
    else {
	// force the write for playlist generation
	ret = gpod_write_db(itdb, mountpoint, NULL);
    }

    if (opts.waveforms) {
        gpod_wave_summary(&wave_stats);
    }

    char duration[32] = { 0 };
    gpod_duration(duration, then, g_get_monotonic_time());
    char xcode_duration[32] = { 0 };
    gpod_duration(xcode_duration, 0, stats.xcode_time);

    char  userterm[128] = { 0 };
    if (gpod_stop) {
	snprintf(userterm, sizeof(userterm), " -- user terminated, %u items ignored", N-added);
    }

    char  stats_size[128] = { 0 };
    if (stats.bytes) {
	gpod_bytes_to_human(stats_size, sizeof(stats_size), stats.bytes, true);
    }


    g_print("iPod total tracks=%u  %u/%u items %s  dupl=%u  music=%u video=%u other=%u  in %s%s (ttl xcode %s)\n", g_list_length(itdb_playlist_mpl(itdb)->members), ret < 0 ? 0 : added, N, stats_size, dupl, stats.music, stats.video, stats.other, duration, userterm, xcode_duration);

    if (gpod_stop) {
	// last, once all is written: for the caller (gpod-signal.h)
	ret = gpod_stopped((unsigned)g_atomic_int_get(&cp_done), N, itdb_err ? itdb_err : wave_err);
    }

    itdb_device_free(itdev);
    itdb_free(itdb);

    gpod_wavedb_close(wavedb);
    wavedb = NULL;
    gpod_cp_destroy();
    g_free(itdb_err);
    g_free(wave_err);

    return ret;
}
