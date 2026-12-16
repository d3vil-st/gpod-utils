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


#include "gpod-wavedb.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#define NTWV_HDR  12

struct wentry {
    struct gpod_wavedb_entry  e;
    guint8*  rec;       // e.size bytes, NULL if the record lies outside the file
    const char*  bad;   // why the record isn't valid, NULL if it is
};

struct gpod_wavedb {
    char*  dir;
    char*  path;
    uint32_t  generation;
    GArray*  entries;   // struct wentry, by dbid
    bool  dirty;
};


static inline uint16_t  _u16(const guint8* p_)  { return (uint16_t)p_[0] | (uint16_t)p_[1] << 8; }
static inline uint32_t  _u32(const guint8* p_)  { return (uint32_t)_u16(p_) | (uint32_t)_u16(p_ + 2) << 16; }
static inline uint64_t  _u64(const guint8* p_)  { return (uint64_t)_u32(p_) | (uint64_t)_u32(p_ + 4) << 32; }
static inline void  _p16(guint8* p_, uint16_t v_)  { p_[0] = v_ & 0xff; p_[1] = v_ >> 8; }
static inline void  _p32(guint8* p_, uint32_t v_)  { _p16(p_, v_ & 0xffff); _p16(p_ + 2, v_ >> 16); }
static inline void  _p64(guint8* p_, uint64_t v_)  { _p32(p_, v_ & 0xffffffff); _p32(p_ + 4, v_ >> 32); }

#define WENTRY(db_, i_)  (&g_array_index((db_)->entries, struct wentry, (i_)))


// NULL if rec_ is an NTWV v1 record the firmware takes, else why not
static const char*  _ntwv_bad(const guint8* rec_, size_t n_)
{
    if (n_ < NTWV_HDR || memcmp(rec_, "NTWV", 4) != 0 || rec_[4] != 1) {
        return "not an NTWV v1 record";
    }
    const unsigned  bars = _u16(rec_ + 5);
    const unsigned  half = rec_[7];
    if (bars == 0 || bars > GPOD_WAVEDB_MAX_BARS || half == 0) {
        return "bad NTWV header";
    }
    if (n_ != NTWV_HDR + bars) {
        return "record size isn't 12 + bars";
    }
    for (unsigned i=0; i<bars; ++i) {
        if (rec_[NTWV_HDR + i] == 0 || rec_[NTWV_HDR + i] > half) {
            return "bar outside 1..half_height";
        }
    }
    return NULL;
}

// position of dbid_ in the entries, or where it would go (*found_ false)
static guint  _search(const struct gpod_wavedb* db_, uint64_t dbid_, bool* found_)
{
    guint  lo = 0;
    guint  hi = db_->entries->len;
    while (lo < hi) {
        const guint  mid = lo + (hi - lo) / 2;
        const uint64_t  d = WENTRY(db_, mid)->e.dbid;
        if (d == dbid_) {
            *found_ = true;
            return mid;
        }
        if (d < dbid_) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    *found_ = false;
    return lo;
}

static void  _wentry_clear(gpointer p_)
{
    struct wentry*  w = (struct wentry*)p_;
    g_free(w->rec);
    w->rec = NULL;
}

/* The file in buf_: false, and why in *why_, when it isn't a v2 WaveformDB or
 * its header or index are broken.  A record alone that is outside the file or
 * invalid keeps its entry, marked bad.
 */
static bool  _parse(struct gpod_wavedb* db_, const guint8* buf_, size_t len_, char** why_)
{
#define BAD(...)  do { *why_ = g_strdup_printf(__VA_ARGS__); return false; } while (0)
    if (len_ < 16 || memcmp(buf_, "mhwd", 4) != 0) {
        BAD("not a WaveformDB");
    }
    const uint32_t  version = _u32(buf_ + 12);
    if (version != GPOD_WAVEDB_VERSION) {
        BAD("version %u, not %u", version, GPOD_WAVEDB_VERSION);
    }
    if (len_ < GPOD_WAVEDB_HEADER_LEN) {
        BAD("short header");
    }
    const uint32_t  header_len = _u32(buf_ + 4);
    const uint32_t  total_len = _u32(buf_ + 8);
    const uint32_t  count = _u32(buf_ + 16);
    const uint32_t  entry_size = _u32(buf_ + 20);
    if (header_len < GPOD_WAVEDB_HEADER_LEN || header_len > len_) {
        BAD("bad header_len %u", header_len);
    }
    if (total_len != len_) {
        BAD("total_len %u, the file is %zu bytes", total_len, len_);
    }
    if (entry_size < GPOD_WAVEDB_ENTRY_SIZE) {
        BAD("bad entry_size %u", entry_size);
    }
    if (count > GPOD_WAVEDB_MAX_ENTRIES) {
        BAD("%u entries, more than %u", count, GPOD_WAVEDB_MAX_ENTRIES);
    }
    const uint64_t  index_end = (uint64_t)header_len + (uint64_t)count * entry_size;
    if (index_end > len_) {
        BAD("the index runs past the end of the file");
    }

    for (uint32_t i=0; i<count; ++i)
    {
        const guint8*  p = buf_ + header_len + (size_t)i * entry_size;
        struct wentry  w = { { _u64(p), _u32(p + 8), _u16(p + 12) }, NULL, NULL };
        if (db_->entries->len && WENTRY(db_, db_->entries->len - 1)->e.dbid >= w.e.dbid) {
            BAD("entry %u: not in dbid order", i);
        }
        if (w.e.offset < index_end || (uint64_t)w.e.offset + w.e.size > len_) {
            w.bad = "record outside the file";
        }
        else {
            w.rec = g_memdup2(buf_ + w.e.offset, w.e.size);
            w.bad = _ntwv_bad(w.rec, w.e.size);
        }
        g_array_append_val(db_->entries, w);
    }
    db_->generation = _u32(buf_ + 24);
    return true;
#undef BAD
}

// v1's data files: W<n>.wvd
static bool  _v1_data_file(const char* name_)
{
    unsigned  n = 0;
    int  end = 0;
    return name_[0] == 'W' && sscanf(name_, "W%u.wvd%n", &n, &end) == 1 && end > 0 && name_[end] == '\0';
}

// v1's data files in the directory: deleted when rm_, else just counted
static unsigned  _v1_data_files(const struct gpod_wavedb* db_, bool rm_)
{
    unsigned  n = 0;
    GDir*  d = g_dir_open(db_->dir, 0, NULL);
    if (d == NULL) {
        return 0;
    }
    const char*  name;
    while ( (name = g_dir_read_name(d)) )
    {
        if (!_v1_data_file(name)) {
            continue;
        }
        ++n;
        if (rm_) {
            char*  path = g_build_filename(db_->dir, name, NULL);
            g_unlink(path);
            g_free(path);
        }
    }
    g_dir_close(d);
    return n;
}

struct gpod_wavedb*  gpod_wavedb_open(const char* mountpoint_, char** warn_)
{
    struct gpod_wavedb*  db = g_new0(struct gpod_wavedb, 1);
    db->dir = g_build_filename(mountpoint_, GPOD_WAVEDB_DIR, NULL);
    db->path = g_build_filename(db->dir, GPOD_WAVEDB_FILE, NULL);
    db->entries = g_array_new(FALSE, TRUE, sizeof(struct wentry));
    g_array_set_clear_func(db->entries, _wentry_clear);
    if (warn_) {
        *warn_ = NULL;
    }

    // v1 left these: the next write deletes them
    db->dirty = _v1_data_files(db, false) > 0;

    gchar*  buf = NULL;
    gsize  len = 0;
    GError*  error = NULL;
    if (!g_file_get_contents(db->path, &buf, &len, &error)) {
        if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            db->dirty = true;
            if (warn_) {
                *warn_ = g_strdup(error->message);
            }
        }
        g_clear_error(&error);
        return db;
    }

    char*  why = NULL;
    if (!_parse(db, (const guint8*)buf, len, &why)) {
        // counts as empty, replaced at the next write
        g_array_set_size(db->entries, 0);
        db->generation = 0;
        db->dirty = true;
        if (warn_) {
            *warn_ = g_strdup_printf("%s: %s", db->path, why);
        }
        g_free(why);
    }
    g_free(buf);
    return db;
}

void  gpod_wavedb_close(struct gpod_wavedb* db_)
{
    if (db_ == NULL) {
        return;
    }
    g_array_free(db_->entries, TRUE);
    g_free(db_->path);
    g_free(db_->dir);
    g_free(db_);
}

bool  gpod_wavedb_exists(const char* mountpoint_)
{
    char*  dir = g_build_filename(mountpoint_, GPOD_WAVEDB_DIR, NULL);
    const bool  there = g_file_test(dir, G_FILE_TEST_IS_DIR);
    g_free(dir);
    return there;
}

guint  gpod_wavedb_count(const struct gpod_wavedb* db_)
{
    return db_->entries->len;
}

const struct gpod_wavedb_entry*  gpod_wavedb_at(const struct gpod_wavedb* db_, guint i_)
{
    return i_ < db_->entries->len ? &WENTRY(db_, i_)->e : NULL;
}

const struct gpod_wavedb_entry*  gpod_wavedb_find(const struct gpod_wavedb* db_, uint64_t dbid_)
{
    bool  found;
    const guint  i = _search(db_, dbid_, &found);
    return found ? &WENTRY(db_, i)->e : NULL;
}

uint32_t  gpod_wavedb_generation(const struct gpod_wavedb* db_)
{
    return db_->generation;
}

bool  gpod_wavedb_dirty(const struct gpod_wavedb* db_)
{
    return db_->dirty;
}

const guint8*  gpod_wavedb_record(const struct gpod_wavedb* db_, const struct gpod_wavedb_entry* e_, size_t* n_, const char** why_)
{
    const char*  dummy;
    const char**  why = why_ ? why_ : &dummy;

    bool  found;
    const guint  i = _search(db_, e_->dbid, &found);
    if (!found) {
        *why = "no such entry";
        return NULL;
    }
    const struct wentry*  w = WENTRY(db_, i);
    if (w->bad) {
        *why = w->bad;
        return NULL;
    }
    *n_ = w->e.size;
    return w->rec;
}

int  gpod_wavedb_put(struct gpod_wavedb* db_, uint64_t dbid_, const guint8* record_, size_t n_)
{
    if (record_ == NULL || _ntwv_bad(record_, n_)) {
        return EINVAL;
    }

    bool  found;
    const guint  at = _search(db_, dbid_, &found);
    if (!found && db_->entries->len >= GPOD_WAVEDB_MAX_ENTRIES) {
        return ENOSPC;
    }

    struct wentry  w = { { dbid_, 0, (uint16_t)n_ }, g_memdup2(record_, n_), NULL };
    if (found) {
        struct wentry*  old = WENTRY(db_, at);
        _wentry_clear(old);
        *old = w;
    }
    else {
        g_array_insert_val(db_->entries, at, w);
    }
    db_->dirty = true;
    return 0;
}

bool  gpod_wavedb_drop(struct gpod_wavedb* db_, uint64_t dbid_)
{
    bool  found;
    const guint  at = _search(db_, dbid_, &found);
    if (!found) {
        return false;
    }
    g_array_remove_index(db_->entries, at);
    db_->dirty = true;
    return true;
}


/* The whole file: header, index, then the records in index order.  An entry
 * whose record lies outside the file it was read from has none to write: it
 * is left out.
 */
static guint8*  _file_bytes(struct gpod_wavedb* db_, uint32_t generation_, size_t* len_)
{
    guint  count = 0;
    size_t  records = 0;
    for (guint i=0; i<db_->entries->len; ++i) {
        const struct wentry*  w = WENTRY(db_, i);
        if (w->rec) {
            ++count;
            records += w->e.size;
        }
    }
    const size_t  index_end = GPOD_WAVEDB_HEADER_LEN + (size_t)count * GPOD_WAVEDB_ENTRY_SIZE;
    const size_t  len = index_end + records;
    guint8*  buf = g_malloc0(len);

    memcpy(buf, "mhwd", 4);
    _p32(buf + 4, GPOD_WAVEDB_HEADER_LEN);
    _p32(buf + 8, (uint32_t)len);
    _p32(buf + 12, GPOD_WAVEDB_VERSION);
    _p32(buf + 16, count);
    _p32(buf + 20, GPOD_WAVEDB_ENTRY_SIZE);
    _p32(buf + 24, generation_);

    guint8*  p = buf + GPOD_WAVEDB_HEADER_LEN;
    size_t  at = index_end;
    for (guint i=0; i<db_->entries->len; ++i) {
        const struct wentry*  w = WENTRY(db_, i);
        if (w->rec == NULL) {
            continue;
        }
        _p64(p, w->e.dbid);
        _p32(p + 8, (uint32_t)at);
        _p16(p + 12, w->e.size);
        memcpy(buf + at, w->rec, w->e.size);
        p += GPOD_WAVEDB_ENTRY_SIZE;
        at += w->e.size;
    }
    *len_ = len;
    return buf;
}

static int  _write_all(int fd_, const guint8* buf_, size_t n_)
{
    while (n_) {
        const ssize_t  w = write(fd_, buf_, n_);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        buf_ += w;
        n_ -= w;
    }
    return 0;
}

static int  _write_file(struct gpod_wavedb* db_, const guint8* buf_, size_t len_)
{
    char*  tmp = g_strconcat(db_->path, ".tmp", NULL);
    int  err = 0;
    const int  fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        err = errno;
    }
    else {
        err = _write_all(fd, buf_, len_);
        if (!err && fsync(fd) < 0) {
            err = errno;
        }
        if (close(fd) < 0 && !err) {
            err = errno;
        }
        if (!err && rename(tmp, db_->path) < 0) {
            err = errno;
        }
        if (err) {
            g_unlink(tmp);
        }
    }
    g_free(tmp);

    if (!err) {
        const int  dfd = open(db_->dir, O_RDONLY);
        if (dfd >= 0) {
            fsync(dfd);
            close(dfd);
        }
    }
    return err;
}

int  gpod_wavedb_commit(struct gpod_wavedb* db_, char** err_)
{
    if (err_) {
        *err_ = NULL;
    }
    if (!db_->dirty) {
        return 0;
    }

    if (g_mkdir_with_parents(db_->dir, 0755) < 0) {
        const int  err = errno;
        if (err_) {
            *err_ = g_strdup_printf("%s: %s", db_->dir, strerror(err));
        }
        return err;
    }

    uint32_t  generation = db_->generation + 1;
    if (generation == 0) {
        generation = 1;
    }
    size_t  len = 0;
    guint8*  buf = _file_bytes(db_, generation, &len);
    const int  err = _write_file(db_, buf, len);
    g_free(buf);
    if (err) {
        if (err_) {
            *err_ = g_strdup_printf("%s: %s", db_->path, strerror(err));
        }
        return err;
    }

    // in step with the file now on disk
    db_->generation = generation;
    uint32_t  at = GPOD_WAVEDB_HEADER_LEN;
    for (guint i=0; i<db_->entries->len; ++i) {
        at += WENTRY(db_, i)->rec ? GPOD_WAVEDB_ENTRY_SIZE : 0;
    }
    for (guint i=0; i<db_->entries->len; )
    {
        struct wentry*  w = WENTRY(db_, i);
        if (w->rec == NULL) {
            g_array_remove_index(db_->entries, i);
            continue;
        }
        w->e.offset = at;
        at += w->e.size;
        ++i;
    }

    _v1_data_files(db_, true);
    db_->dirty = false;
    return 0;
}
