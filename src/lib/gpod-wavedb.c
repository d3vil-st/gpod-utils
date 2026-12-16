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

#define MHWD_LEN  64
#define MHWF_LEN  16
#define MHWI_LEN  32
#define NTWV_HDR  12
#define DEFAULT_SLOT  (NTWV_HDR + 204)

struct wfile {
    uint16_t  file_no;
    uint32_t  slot_size;
    int       fd;
    bool      rw;
    uint32_t  nslots;     // whole slots in the file
    GByteArray*  disk;    // per slot: the index on disk points at it
    GByteArray*  mem;     // per slot: an entry in memory points at it
    bool      written;    // data written since the last commit
};

struct gpod_wavedb {
    char*  dir;
    char*  index;
    uint32_t  generation;
    GArray*  files;       // struct wfile
    GArray*  entries;     // struct gpod_wavedb_entry, by dbid
    bool  dirty;
};


static inline uint16_t  _u16(const guint8* p_)  { return (uint16_t)p_[0] | (uint16_t)p_[1] << 8; }
static inline uint32_t  _u32(const guint8* p_)  { return (uint32_t)_u16(p_) | (uint32_t)_u16(p_ + 2) << 16; }
static inline uint64_t  _u64(const guint8* p_)  { return (uint64_t)_u32(p_) | (uint64_t)_u32(p_ + 4) << 32; }
static inline void  _p16(guint8* p_, uint16_t v_)  { p_[0] = v_ & 0xff; p_[1] = v_ >> 8; }
static inline void  _p32(guint8* p_, uint32_t v_)  { _p16(p_, v_ & 0xffff); _p16(p_ + 2, v_ >> 16); }
static inline void  _p64(guint8* p_, uint64_t v_)  { _p32(p_, v_ & 0xffffffff); _p32(p_ + 4, v_ >> 32); }


uint32_t  gpod_wavedb_path_key(const char* ipod_path_)
{
    // the last two parts: "Fxx/name"
    const char*  start = ipod_path_;
    unsigned  seps = 0;
    for (const char* p = ipod_path_ + strlen(ipod_path_); p > ipod_path_; ) {
        --p;
        if (*p == '/' || *p == '\\' || *p == ':') {
            if (++seps == 2) {
                start = p + 1;
                break;
            }
        }
    }

    uint32_t  h = 2166136261u;
    for (const unsigned char* p = (const unsigned char*)start; *p; ++p) {
        unsigned char  c = *p;
        if (c == '\\' || c == ':') {
            c = '/';
        }
        else if (c >= 'A' && c <= 'Z') {
            c = c - 'A' + 'a';
        }
        h = (h ^ c) * 16777619u;
    }
    return h ? h : 1;
}


static void  _flag_set(GByteArray* a_, uint32_t i_, guint8 v_)
{
    if (i_ >= a_->len) {
        const guint  old = a_->len;
        g_byte_array_set_size(a_, i_ + 1);
        memset(a_->data + old, 0, a_->len - old);
    }
    a_->data[i_] = v_;
}

static inline bool  _flag(const GByteArray* a_, uint32_t i_)
{
    return i_ < a_->len && a_->data[i_];
}

static char*  _wfile_path(const struct gpod_wavedb* db_, uint16_t file_no_)
{
    char  name[32];
    snprintf(name, sizeof(name), "W%u.wvd", (unsigned)file_no_);
    return g_build_filename(db_->dir, name, NULL);
}

static struct wfile*  _file(const struct gpod_wavedb* db_, uint16_t file_no_)
{
    for (guint i=0; i<db_->files->len; ++i) {
        struct wfile*  f = &g_array_index(db_->files, struct wfile, i);
        if (f->file_no == file_no_) {
            return f;
        }
    }
    return NULL;
}

static struct wfile*  _file_add(struct gpod_wavedb* db_, uint16_t file_no_, uint32_t slot_size_)
{
    struct wfile  f = { 0 };
    f.file_no = file_no_;
    f.slot_size = slot_size_;
    f.fd = -1;
    f.disk = g_byte_array_new();
    f.mem = g_byte_array_new();

    char*  path = _wfile_path(db_, file_no_);
    struct stat  st;
    if (g_stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        f.nslots = st.st_size / slot_size_;
    }
    g_free(path);

    g_array_append_val(db_->files, f);
    return &g_array_index(db_->files, struct wfile, db_->files->len - 1);
}

static void  _file_close(struct wfile* f_)
{
    if (f_->fd >= 0) {
        close(f_->fd);
        f_->fd = -1;
    }
}

static void  _file_free(struct wfile* f_)
{
    _file_close(f_);
    g_byte_array_free(f_->disk, TRUE);
    g_byte_array_free(f_->mem, TRUE);
}

// the file's descriptor, read-write when write_ (created if need be)
static int  _fd(struct gpod_wavedb* db_, struct wfile* f_, bool write_)
{
    if (f_->fd >= 0 && (f_->rw || !write_)) {
        return f_->fd;
    }
    _file_close(f_);

    char*  path = _wfile_path(db_, f_->file_no);
    if (write_) {
        g_mkdir_with_parents(db_->dir, 0755);
        f_->fd = open(path, O_RDWR | O_CREAT, 0644);
        f_->rw = true;
    }
    else {
        f_->fd = open(path, O_RDONLY);
        f_->rw = false;
    }
    g_free(path);
    return f_->fd;
}

static int  _pwrite_all(int fd_, const void* buf_, size_t n_, off_t at_)
{
    const guint8*  p = (const guint8*)buf_;
    while (n_) {
        const ssize_t  w = pwrite(fd_, p, n_, at_);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        p += w;
        n_ -= w;
        at_ += w;
    }
    return 0;
}

static ssize_t  _pread_all(int fd_, void* buf_, size_t n_, off_t at_)
{
    guint8*  p = (guint8*)buf_;
    size_t  got = 0;
    while (got < n_) {
        const ssize_t  r = pread(fd_, p + got, n_ - got, at_ + got);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        got += r;
    }
    return got;
}


// position of dbid_ in the entries, or where it would go (*found_ false)
static guint  _search(const struct gpod_wavedb* db_, uint64_t dbid_, bool* found_)
{
    guint  lo = 0;
    guint  hi = db_->entries->len;
    while (lo < hi) {
        const guint  mid = lo + (hi - lo) / 2;
        const uint64_t  d = g_array_index(db_->entries, struct gpod_wavedb_entry, mid).dbid;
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

static bool  _parse(struct gpod_wavedb* db_, const guint8* buf_, size_t len_, char** why_)
{
#define BAD(...)  do { *why_ = g_strdup_printf(__VA_ARGS__); return false; } while (0)
    if (len_ < MHWD_LEN || memcmp(buf_, "mhwd", 4) != 0) {
        BAD("not a WaveformDB");
    }
    const uint32_t  hl = _u32(buf_ + 4);
    if (hl < MHWD_LEN || hl > len_ || _u32(buf_ + 8) != len_) {
        BAD("bad header");
    }
    if (_u32(buf_ + 12) != GPOD_WAVEDB_VERSION) {
        BAD("version %u, not %u", _u32(buf_ + 12), GPOD_WAVEDB_VERSION);
    }
    const uint32_t  nfiles = _u32(buf_ + 16);
    const uint32_t  nentries = _u32(buf_ + 20);
    db_->generation = _u32(buf_ + 24);

    size_t  off = hl;
    for (uint32_t i=0; i<nfiles; ++i)
    {
        if (off + 8 > len_ || memcmp(buf_ + off, "mhwf", 4) != 0) {
            BAD("data file %u: not an mhwf", i);
        }
        const uint32_t  chl = _u32(buf_ + off + 4);
        if (chl < MHWF_LEN || off + chl > len_) {
            BAD("data file %u: bad length", i);
        }
        const uint16_t  file_no = _u16(buf_ + off + 8);
        const uint32_t  slot_size = _u32(buf_ + off + 12);
        if (file_no == 0 || _file(db_, file_no) || slot_size <= NTWV_HDR || slot_size > NTWV_HDR + GPOD_WAVEDB_MAX_BARS) {
            BAD("data file %u: bad file_no %u or slot_size %u", i, file_no, slot_size);
        }
        _file_add(db_, file_no, slot_size);
        off += chl;
    }

    for (uint32_t i=0; i<nentries; ++i)
    {
        if (off + 8 > len_ || memcmp(buf_ + off, "mhwi", 4) != 0) {
            BAD("entry %u: not an mhwi", i);
        }
        const uint32_t  chl = _u32(buf_ + off + 4);
        if (chl < MHWI_LEN || off + chl > len_) {
            BAD("entry %u: bad length", i);
        }
        struct gpod_wavedb_entry  e = {
            .dbid = _u64(buf_ + off + 8),
            .path_key = _u32(buf_ + off + 16),
            .file_no = _u16(buf_ + off + 20),
            .slot = _u32(buf_ + off + 24)
        };
        struct wfile*  f = _file(db_, e.file_no);
        if (f == NULL) {
            BAD("entry %u: data file %u not listed", i, e.file_no);
        }
        if (db_->entries->len && g_array_index(db_->entries, struct gpod_wavedb_entry, db_->entries->len - 1).dbid >= e.dbid) {
            BAD("entry %u: not in dbid order", i);
        }
        if (_flag(f->mem, e.slot)) {
            BAD("entry %u: slot %u of W%u used twice", i, e.slot, e.file_no);
        }
        _flag_set(f->disk, e.slot, 1);
        _flag_set(f->mem, e.slot, 1);
        g_array_append_val(db_->entries, e);
        off += chl;
    }
    if (off != len_) {
        BAD("%zu bytes after the last entry", len_ - off);
    }
    return true;
#undef BAD
}

static void  _reset(struct gpod_wavedb* db_)
{
    for (guint i=0; i<db_->files->len; ++i) {
        _file_free(&g_array_index(db_->files, struct wfile, i));
    }
    g_array_set_size(db_->files, 0);
    g_array_set_size(db_->entries, 0);
    db_->generation = 0;
}

struct gpod_wavedb*  gpod_wavedb_open(const char* mountpoint_, char** warn_)
{
    struct gpod_wavedb*  db = g_new0(struct gpod_wavedb, 1);
    db->dir = g_build_filename(mountpoint_, GPOD_WAVEDB_DIR, NULL);
    db->index = g_build_filename(db->dir, GPOD_WAVEDB_INDEX, NULL);
    db->files = g_array_new(FALSE, TRUE, sizeof(struct wfile));
    db->entries = g_array_new(FALSE, TRUE, sizeof(struct gpod_wavedb_entry));
    if (warn_) {
        *warn_ = NULL;
    }

    gchar*  buf = NULL;
    gsize  len = 0;
    GError*  error = NULL;
    if (!g_file_get_contents(db->index, &buf, &len, &error)) {
        if (warn_ && !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            *warn_ = g_strdup(error->message);
        }
        g_clear_error(&error);
        return db;
    }

    char*  why = NULL;
    if (!_parse(db, (const guint8*)buf, len, &why)) {
        _reset(db);  // unreadable: start empty, as if there was none
        if (warn_) {
            *warn_ = g_strdup_printf("%s: %s", db->index, why);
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
    _reset(db_);
    g_array_free(db_->files, TRUE);
    g_array_free(db_->entries, TRUE);
    g_free(db_->index);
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

const struct gpod_wavedb_entry*  gpod_wavedb_entries(const struct gpod_wavedb* db_)
{
    return (const struct gpod_wavedb_entry*)db_->entries->data;
}

const struct gpod_wavedb_entry*  gpod_wavedb_find(const struct gpod_wavedb* db_, uint64_t dbid_)
{
    bool  found;
    const guint  i = _search(db_, dbid_, &found);
    return found ? &g_array_index(db_->entries, struct gpod_wavedb_entry, i) : NULL;
}

uint32_t  gpod_wavedb_slot_size(const struct gpod_wavedb* db_, uint16_t file_no_)
{
    const struct wfile*  f = _file(db_, file_no_);
    return f ? f->slot_size : 0;
}

bool  gpod_wavedb_dirty(const struct gpod_wavedb* db_)
{
    return db_->dirty;
}

static bool  _ntwv_ok(const guint8* rec_, size_t n_)
{
    return n_ > NTWV_HDR && memcmp(rec_, "NTWV", 4) == 0 && rec_[4] == 1 &&
           (size_t)_u16(rec_ + 5) + NTWV_HDR == n_ && rec_[7] > 0;
}

guint8*  gpod_wavedb_read(struct gpod_wavedb* db_, const struct gpod_wavedb_entry* e_, size_t* n_, const char** why_)
{
    const char*  dummy;
    const char**  why = why_ ? why_ : &dummy;

    struct wfile*  f = _file(db_, e_->file_no);
    if (f == NULL) {
        *why = "data file not listed";
        return NULL;
    }
    if (e_->slot >= f->nslots) {
        *why = "slot past the end of its data file";
        return NULL;
    }
    const int  fd = _fd(db_, f, false);
    if (fd < 0) {
        *why = "data file can't be read";
        return NULL;
    }
    guint8*  rec = g_malloc(f->slot_size);
    if (_pread_all(fd, rec, f->slot_size, (off_t)e_->slot * f->slot_size) != (ssize_t)f->slot_size) {
        *why = "data file can't be read";
        g_free(rec);
        return NULL;
    }
    if (!_ntwv_ok(rec, f->slot_size)) {
        *why = "not an NTWV v1 record filling its slot";
        g_free(rec);
        return NULL;
    }
    *n_ = f->slot_size;
    return rec;
}

static uint16_t  _new_file_no(const struct gpod_wavedb* db_)
{
    for (uint32_t n=1; n<=0xffff; ++n)
    {
        if (_file(db_, n)) {
            continue;
        }
        // not one left over on disk either
        char*  path = _wfile_path(db_, n);
        const bool  there = g_file_test(path, G_FILE_TEST_EXISTS);
        g_free(path);
        if (!there) {
            return (uint16_t)n;
        }
    }
    return 0;
}

/* the first slot neither index uses: a free one in the file, or one past its
 * end (past any slot the index on disk points at beyond a short file)
 */
static uint32_t  _free_slot(const struct wfile* f_)
{
    uint32_t  i = 0;
    while (_flag(f_->disk, i) || _flag(f_->mem, i)) {
        ++i;
    }
    return i;
}

int  gpod_wavedb_put(struct gpod_wavedb* db_, uint64_t dbid_, const char* ipod_path_, const guint8* record_, size_t n_)
{
    if (!_ntwv_ok(record_, n_) || n_ > NTWV_HDR + GPOD_WAVEDB_MAX_BARS) {
        return EINVAL;
    }

    bool  found;
    guint  at = _search(db_, dbid_, &found);
    if (!found && db_->entries->len >= GPOD_WAVEDB_MAX_ENTRIES) {
        return ENOSPC;
    }

    struct wfile*  f = NULL;
    for (guint i=0; i<db_->files->len; ++i) {
        struct wfile*  x = &g_array_index(db_->files, struct wfile, i);
        if (x->slot_size == n_) {
            f = x;
            break;
        }
    }
    if (f == NULL) {
        const uint16_t  file_no = _new_file_no(db_);
        if (file_no == 0) {
            return ENOSPC;
        }
        f = _file_add(db_, file_no, n_);
        f->nslots = 0;  // a new file starts empty
    }

    const int  fd = _fd(db_, f, true);
    if (fd < 0) {
        return errno;
    }
    const uint32_t  slot = _free_slot(f);
    const int  err = _pwrite_all(fd, record_, n_, (off_t)slot * f->slot_size);
    if (err) {
        return err;
    }
    f->written = true;
    if (slot >= f->nslots) {
        f->nslots = slot + 1;
    }
    _flag_set(f->mem, slot, 1);

    if (found) {
        // the old slot is free once the new index is on disk
        struct gpod_wavedb_entry*  e = &g_array_index(db_->entries, struct gpod_wavedb_entry, at);
        struct wfile*  old = _file(db_, e->file_no);
        if (old) {
            _flag_set(old->mem, e->slot, 0);
        }
        e->file_no = f->file_no;
        e->slot = slot;
        e->path_key = gpod_wavedb_path_key(ipod_path_);
    }
    else {
        const struct gpod_wavedb_entry  e = { dbid_, gpod_wavedb_path_key(ipod_path_), f->file_no, slot };
        g_array_insert_val(db_->entries, at, e);
    }
    db_->dirty = true;
    return 0;
}

bool  gpod_wavedb_set_path(struct gpod_wavedb* db_, uint64_t dbid_, const char* ipod_path_)
{
    bool  found;
    const guint  at = _search(db_, dbid_, &found);
    if (!found) {
        return false;
    }
    struct gpod_wavedb_entry*  e = &g_array_index(db_->entries, struct gpod_wavedb_entry, at);
    const uint32_t  key = gpod_wavedb_path_key(ipod_path_);
    if (e->path_key == key) {
        return false;
    }
    e->path_key = key;
    db_->dirty = true;
    return true;
}

bool  gpod_wavedb_drop(struct gpod_wavedb* db_, uint64_t dbid_)
{
    bool  found;
    const guint  at = _search(db_, dbid_, &found);
    if (!found) {
        return false;
    }
    const struct gpod_wavedb_entry*  e = &g_array_index(db_->entries, struct gpod_wavedb_entry, at);
    struct wfile*  f = _file(db_, e->file_no);
    if (f) {
        _flag_set(f->mem, e->slot, 0);
    }
    g_array_remove_index(db_->entries, at);
    db_->dirty = true;
    return true;
}


static unsigned  _live(const struct wfile* f_)
{
    unsigned  n = 0;
    for (guint i=0; i<f_->mem->len; ++i) {
        n += f_->mem->data[i] ? 1 : 0;
    }
    return n;
}

/* a data file more than a quarter free: its live records go densely into a
 * new file; the old one goes once the index pointing at the new is on disk
 */
static int  _compact(struct gpod_wavedb* db_)
{
    const guint  nfiles = db_->files->len;
    for (guint fi=0; fi<nfiles; ++fi)
    {
        struct wfile*  f = &g_array_index(db_->files, struct wfile, fi);
        const unsigned  live = _live(f);
        if (live == 0 || f->nslots == 0 || (f->nslots - live) * 4 <= f->nslots) {
            continue;
        }

        const uint16_t  file_no = _new_file_no(db_);
        if (file_no == 0) {
            return 0;
        }
        const uint16_t  old_no = f->file_no;
        const uint32_t  slot_size = f->slot_size;
        struct wfile*  nf = _file_add(db_, file_no, slot_size);  // may move the array
        nf->nslots = 0;
        f = _file(db_, old_no);

        const int  ofd = _fd(db_, f, false);
        const int  nfd = _fd(db_, nf, true);
        if (ofd < 0 || nfd < 0) {
            return errno ? errno : EIO;
        }

        guint8*  rec = g_malloc(slot_size);
        for (guint i=0; i<db_->entries->len; ++i)
        {
            struct gpod_wavedb_entry*  e = &g_array_index(db_->entries, struct gpod_wavedb_entry, i);
            if (e->file_no != old_no) {
                continue;
            }
            if (_pread_all(ofd, rec, slot_size, (off_t)e->slot * slot_size) != (ssize_t)slot_size) {
                memset(rec, 0, slot_size);  // unreadable: it stays as unreadable as it was
            }
            const int  err = _pwrite_all(nfd, rec, slot_size, (off_t)nf->nslots * slot_size);
            if (err) {
                g_free(rec);
                return err;
            }
            _flag_set(f->mem, e->slot, 0);
            e->file_no = file_no;
            e->slot = nf->nslots;
            _flag_set(nf->mem, nf->nslots, 1);
            ++nf->nslots;
        }
        g_free(rec);
        nf->written = true;
        db_->dirty = true;
    }
    return 0;
}

static guint8*  _index_bytes(struct gpod_wavedb* db_, GArray* listed_, size_t* len_)
{
    const size_t  len = MHWD_LEN + (size_t)listed_->len * MHWF_LEN + (size_t)db_->entries->len * MHWI_LEN;
    guint8*  buf = g_malloc0(len);

    memcpy(buf, "mhwd", 4);
    _p32(buf + 4, MHWD_LEN);
    _p32(buf + 8, len);
    _p32(buf + 12, GPOD_WAVEDB_VERSION);
    _p32(buf + 16, listed_->len);
    _p32(buf + 20, db_->entries->len);
    _p32(buf + 24, db_->generation);

    guint8*  p = buf + MHWD_LEN;
    for (guint i=0; i<listed_->len; ++i, p += MHWF_LEN) {
        const struct wfile*  f = _file(db_, g_array_index(listed_, uint16_t, i));
        memcpy(p, "mhwf", 4);
        _p32(p + 4, MHWF_LEN);
        _p16(p + 8, f->file_no);
        _p32(p + 12, f->slot_size);
    }
    for (guint i=0; i<db_->entries->len; ++i, p += MHWI_LEN) {
        const struct gpod_wavedb_entry*  e = &g_array_index(db_->entries, struct gpod_wavedb_entry, i);
        memcpy(p, "mhwi", 4);
        _p32(p + 4, MHWI_LEN);
        _p64(p + 8, e->dbid);
        _p32(p + 16, e->path_key);
        _p16(p + 20, e->file_no);
        _p32(p + 24, e->slot);
    }
    *len_ = len;
    return buf;
}

static int  _write_index(struct gpod_wavedb* db_, const guint8* buf_, size_t len_)
{
    char*  tmp = g_strconcat(db_->index, ".tmp", NULL);
    int  err = 0;
    const int  fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        err = errno;
    }
    else {
        err = _pwrite_all(fd, buf_, len_, 0);
        if (!err && fsync(fd) < 0) {
            err = errno;
        }
        if (close(fd) < 0 && !err) {
            err = errno;
        }
        if (!err && rename(tmp, db_->index) < 0) {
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

// data files on disk that the index doesn't list: left over, not ours to keep
static void  _rm_unlisted(struct gpod_wavedb* db_)
{
    GDir*  d = g_dir_open(db_->dir, 0, NULL);
    if (d == NULL) {
        return;
    }
    const char*  name;
    while ( (name = g_dir_read_name(d)) )
    {
        unsigned  n = 0;
        char  tail[8] = { 0 };
        if (sscanf(name, "W%u.%7s", &n, tail) == 2 && strcmp(tail, "wvd") == 0 && n >= 1 && n <= 0xffff && _file(db_, n) == NULL) {
            char*  path = g_build_filename(db_->dir, name, NULL);
            g_unlink(path);
            g_free(path);
        }
    }
    g_dir_close(d);
}

int  gpod_wavedb_commit(struct gpod_wavedb* db_, bool compact_, char** err_)
{
    if (err_) {
        *err_ = NULL;
    }
    int  err = 0;
    if (compact_ && (err = _compact(db_))) {
        if (err_) {
            *err_ = g_strdup_printf("compacting: %s", strerror(err));
        }
        return err;
    }
    if (!db_->dirty) {
        return 0;
    }

    // 1. the data first
    for (guint i=0; i<db_->files->len; ++i) {
        struct wfile*  f = &g_array_index(db_->files, struct wfile, i);
        if (f->written && f->fd >= 0 && fsync(f->fd) < 0) {
            err = errno;
            if (err_) {
                *err_ = g_strdup_printf("W%u.wvd: %s", (unsigned)f->file_no, strerror(err));
            }
            return err;
        }
        f->written = false;
    }

    // 2. then the index: the files with live slots (at least one listed)
    GArray*  listed = g_array_new(FALSE, FALSE, sizeof(uint16_t));
    for (guint i=0; i<db_->files->len; ++i) {
        const struct wfile*  f = &g_array_index(db_->files, struct wfile, i);
        if (_live(f)) {
            g_array_append_val(listed, f->file_no);
        }
    }
    if (listed->len == 0) {
        struct wfile*  f = _file(db_, 1);
        if (f == NULL) {
            f = db_->files->len ? &g_array_index(db_->files, struct wfile, 0) : _file_add(db_, 1, DEFAULT_SLOT);
        }
        g_array_append_val(listed, f->file_no);
    }

    g_mkdir_with_parents(db_->dir, 0755);
    ++db_->generation;
    size_t  len = 0;
    guint8*  buf = _index_bytes(db_, listed, &len);
    err = _write_index(db_, buf, len);
    g_free(buf);
    if (err) {
        --db_->generation;
        if (err_) {
            *err_ = g_strdup_printf("%s: %s", db_->index, strerror(err));
        }
        g_array_free(listed, TRUE);
        return err;
    }

    // 3. only now: free the slots the index left, drop the files it doesn't list
    static const guint8  zeros[NTWV_HDR + GPOD_WAVEDB_MAX_BARS] = { 0 };
    for (guint i=0; i<db_->files->len; )
    {
        struct wfile*  f = &g_array_index(db_->files, struct wfile, i);
        bool  keep = false;
        for (guint j=0; j<listed->len; ++j) {
            keep |= g_array_index(listed, uint16_t, j) == f->file_no;
        }
        if (!keep) {
            char*  path = _wfile_path(db_, f->file_no);
            _file_free(f);
            g_unlink(path);
            g_free(path);
            g_array_remove_index(db_->files, i);
            continue;
        }

        uint32_t  used_to = 0;  // past the last live slot
        for (uint32_t s=0; s<f->nslots; ++s) {
            if (_flag(f->mem, s)) {
                used_to = s + 1;
            }
        }
        const int  fd = f->nslots ? _fd(db_, f, true) : -1;
        if (fd >= 0) {
            for (uint32_t s=0; s<used_to; ++s) {
                if (!_flag(f->mem, s) && _flag(f->disk, s)) {
                    _pwrite_all(fd, zeros, f->slot_size, (off_t)s * f->slot_size);
                }
            }
            if (used_to < f->nslots && ftruncate(fd, (off_t)used_to * f->slot_size) == 0) {
                f->nslots = used_to;
            }
        }
        else if (f->nslots == 0) {
            // a listed file must be there, even empty
            _fd(db_, f, true);
        }
        g_byte_array_set_size(f->disk, 0);
        for (uint32_t s=0; s<f->mem->len; ++s) {
            _flag_set(f->disk, s, f->mem->data[s]);
        }
        ++i;
    }
    g_array_free(listed, TRUE);
    _rm_unlisted(db_);

    db_->dirty = false;
    return 0;
}
