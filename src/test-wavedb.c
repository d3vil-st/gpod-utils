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


/* WaveformDB v2 (gpod-wavedb.h) and the music-only rule (gpod-waveform.h):
 * each test works on an empty fake iPod mount point in a temporary directory
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <glib.h>
#include <glib/gstdio.h>
#include <gpod/itdb.h>

#include "lib/gpod-wavedb.h"
#include "lib/gpod-waveform.h"


static char*  _mnt(void)
{
    GError*  error = NULL;
    char*  mnt = g_dir_make_tmp("test-wavedb-XXXXXX", &error);
    g_assert_no_error(error);
    return mnt;
}

static char*  _path(const char* mnt_, const char* name_)
{
    return g_build_filename(mnt_, GPOD_WAVEDB_DIR, name_, NULL);
}

static void  _put_file(const char* mnt_, const char* name_, const guint8* data_, gsize n_)
{
    char*  dir = g_build_filename(mnt_, GPOD_WAVEDB_DIR, NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0755), ==, 0);
    char*  path = _path(mnt_, name_);
    GError*  error = NULL;
    g_file_set_contents(path, (const char*)data_, n_, &error);
    g_assert_no_error(error);
    g_free(path);
    g_free(dir);
}

static guint8*  _get_file(const char* mnt_, const char* name_, gsize* n_)
{
    char*  path = _path(mnt_, name_);
    gchar*  data = NULL;
    GError*  error = NULL;
    g_file_get_contents(path, &data, n_, &error);
    g_assert_no_error(error);
    g_free(path);
    return (guint8*)data;
}

static bool  _there(const char* mnt_, const char* name_)
{
    char*  path = _path(mnt_, name_);
    const bool  there = g_file_test(path, G_FILE_TEST_EXISTS);
    g_free(path);
    return there;
}

static void  _rm_mnt(char* mnt_)
{
    char*  dir = g_build_filename(mnt_, GPOD_WAVEDB_DIR, NULL);
    GDir*  d = g_dir_open(dir, 0, NULL);
    if (d) {
        const char*  name;
        while ( (name = g_dir_read_name(d)) ) {
            char*  path = g_build_filename(dir, name, NULL);
            g_unlink(path);
            g_free(path);
        }
        g_dir_close(d);
    }
    g_rmdir(dir);
    g_free(dir);
    dir = g_build_filename(mnt_, "iPod_Control", NULL);
    g_rmdir(dir);
    g_free(dir);
    g_rmdir(mnt_);
    g_free(mnt_);
}

// an NTWV v1 record: 204 bars of value_, half height 12, 183840 ms
static guint8*  _record(guint8 value_, size_t* n_)
{
    const unsigned  bars = 204;
    guint8*  r = g_malloc(12 + bars);
    memcpy(r, "NTWV", 4);
    r[4] = 1;
    r[5] = bars & 0xff;
    r[6] = bars >> 8;
    r[7] = 12;
    const uint32_t  ms = 183840;
    r[8] = ms & 0xff;
    r[9] = (ms >> 8) & 0xff;
    r[10] = (ms >> 16) & 0xff;
    r[11] = ms >> 24;
    memset(r + 12, value_, bars);
    *n_ = 12 + bars;
    return r;
}

static void  _hex(GByteArray* a_, const char* hex_)
{
    for (const char* p=hex_; *p; ) {
        if (*p == ' ') {
            ++p;
            continue;
        }
        const guint8  b = (guint8)(g_ascii_xdigit_value(p[0]) << 4 | g_ascii_xdigit_value(p[1]));
        g_byte_array_append(a_, &b, 1);
        p += 2;
    }
}

#define DBID_A  G_GUINT64_CONSTANT(0x0123456789abcdef)
#define DBID_B  G_GUINT64_CONSTANT(0x0fedcba987654321)


/* the spec's example, section 6, byte for byte: the rows as the spec gives
 * them, then the two records (all 3, all 7)
 */
static GByteArray*  _example(void)
{
    GByteArray*  a = g_byte_array_new();
    _hex(a, "6d 68 77 64 20 00 00 00 f0 01 00 00 02 00 00 00");
    _hex(a, "02 00 00 00 10 00 00 00 01 00 00 00 00 00 00 00");
    _hex(a, "ef cd ab 89 67 45 23 01 40 00 00 00 d8 00 00 00");
    _hex(a, "21 43 65 87 a9 cb ed 0f 18 01 00 00 d8 00 00 00");
    _hex(a, "4e 54 57 56 01 cc 00 0c 20 ce 02 00");
    for (int i=0; i<204; ++i) _hex(a, "03");
    _hex(a, "4e 54 57 56 01 cc 00 0c 20 ce 02 00");
    for (int i=0; i<204; ++i) _hex(a, "07");
    g_assert_cmpuint(a->len, ==, 496);
    return a;
}

static void  test_spec_example_write(void)
{
    char*  mnt = _mnt();
    char*  warn = NULL;
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, &warn);
    g_assert_null(warn);
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 0);
    g_assert_false(gpod_wavedb_dirty(db));

    // out of order on purpose: the writer sorts
    size_t  n3, n7;
    guint8*  r3 = _record(3, &n3);
    guint8*  r7 = _record(7, &n7);
    g_assert_cmpint(gpod_wavedb_put(db, DBID_B, r7, n7), ==, 0);
    g_assert_cmpint(gpod_wavedb_put(db, DBID_A, r3, n3), ==, 0);
    g_assert_true(gpod_wavedb_dirty(db));

    char*  err = NULL;
    g_assert_cmpint(gpod_wavedb_commit(db, &err), ==, 0);
    g_assert_null(err);
    g_assert_false(gpod_wavedb_dirty(db));
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 1);
    gpod_wavedb_close(db);

    gsize  len = 0;
    guint8*  file = _get_file(mnt, GPOD_WAVEDB_FILE, &len);
    GByteArray*  want = _example();
    g_assert_cmpmem(file, len, want->data, want->len);
    g_assert_false(_there(mnt, GPOD_WAVEDB_FILE ".tmp"));

    g_byte_array_free(want, TRUE);
    g_free(file);
    g_free(r3);
    g_free(r7);
    _rm_mnt(mnt);
}

static void  test_spec_example_read(void)
{
    char*  mnt = _mnt();
    GByteArray*  ex = _example();
    _put_file(mnt, GPOD_WAVEDB_FILE, ex->data, ex->len);

    char*  warn = NULL;
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, &warn);
    g_assert_null(warn);
    g_assert_false(gpod_wavedb_dirty(db));
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 2);
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 1);

    const struct gpod_wavedb_entry*  a = gpod_wavedb_at(db, 0);
    const struct gpod_wavedb_entry*  b = gpod_wavedb_at(db, 1);
    g_assert_cmphex(a->dbid, ==, DBID_A);
    g_assert_cmpuint(a->offset, ==, 0x40);
    g_assert_cmpuint(a->size, ==, 216);
    g_assert_cmphex(b->dbid, ==, DBID_B);
    g_assert_cmpuint(b->offset, ==, 0x118);
    g_assert_cmpuint(b->size, ==, 216);
    g_assert_true(gpod_wavedb_find(db, DBID_B) == b);
    g_assert_null(gpod_wavedb_find(db, 42));

    size_t  n = 0;
    const char*  why = NULL;
    const guint8*  rec = gpod_wavedb_record(db, a, &n, &why);
    g_assert_nonnull(rec);
    g_assert_cmpmem(rec, n, ex->data + 0x40, 216);
    rec = gpod_wavedb_record(db, b, &n, &why);
    g_assert_nonnull(rec);
    g_assert_cmpmem(rec, n, ex->data + 0x118, 216);

    // nothing changed: nothing written
    char*  err = NULL;
    g_assert_cmpint(gpod_wavedb_commit(db, &err), ==, 0);
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 1);

    // a drop: the whole file again, generation + 1
    g_assert_true(gpod_wavedb_drop(db, DBID_A));
    g_assert_false(gpod_wavedb_drop(db, DBID_A));
    g_assert_cmpint(gpod_wavedb_commit(db, &err), ==, 0);
    gpod_wavedb_close(db);

    gsize  len = 0;
    guint8*  file = _get_file(mnt, GPOD_WAVEDB_FILE, &len);
    GByteArray*  want = g_byte_array_new();
    _hex(want, "6d 68 77 64 20 00 00 00 08 01 00 00 02 00 00 00");
    _hex(want, "01 00 00 00 10 00 00 00 02 00 00 00 00 00 00 00");
    _hex(want, "21 43 65 87 a9 cb ed 0f 30 00 00 00 d8 00 00 00");
    g_byte_array_append(want, ex->data + 0x118, 216);
    g_assert_cmpmem(file, len, want->data, want->len);

    g_byte_array_free(want, TRUE);
    g_byte_array_free(ex, TRUE);
    g_free(file);
    _rm_mnt(mnt);
}

static void  test_sorted(void)
{
    char*  mnt = _mnt();
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, NULL);

    // unsigned order: the top bit set sorts last; bars of differing counts
    GRand*  rnd = g_rand_new_with_seed(1234);
    const uint64_t  fixed[] = { G_GUINT64_CONSTANT(0xffffffffffffffff), G_GUINT64_CONSTANT(0x8000000000000000), 0, 1 };
    for (unsigned i=0; i<500; ++i)
    {
        const uint64_t  dbid = i < G_N_ELEMENTS(fixed) ? fixed[i] : (uint64_t)g_rand_int(rnd) << 32 | g_rand_int(rnd);
        const unsigned  bars = 1 + g_rand_int_range(rnd, 0, 512);
        guint8*  r = g_malloc(12 + bars);
        memcpy(r, "NTWV\1", 5);
        r[5] = bars & 0xff;
        r[6] = bars >> 8;
        r[7] = 12;
        memset(r + 8, 0, 4);
        for (unsigned b=0; b<bars; ++b) {
            r[12 + b] = 1 + g_rand_int_range(rnd, 0, 12);
        }
        g_assert_cmpint(gpod_wavedb_put(db, dbid, r, 12 + bars), ==, 0);
        g_free(r);
    }
    // the same dbid again replaces
    size_t  n;
    guint8*  r3 = _record(3, &n);
    g_assert_cmpint(gpod_wavedb_put(db, 1, r3, n), ==, 0);
    const guint  count = gpod_wavedb_count(db);
    g_assert_cmpuint(count, ==, 500);
    g_assert_cmpint(gpod_wavedb_commit(db, NULL), ==, 0);
    gpod_wavedb_close(db);

    gsize  len = 0;
    guint8*  f = _get_file(mnt, GPOD_WAVEDB_FILE, &len);
    g_assert_cmpuint(len, >=, 32);
    g_assert_cmpmem(f, 4, "mhwd", 4);
    #define U16(p)  ((uint32_t)(p)[0] | (uint32_t)(p)[1] << 8)
    #define U32(p)  (U16(p) | U16((p) + 2) << 16)
    #define U64(p)  ((uint64_t)U32(p) | (uint64_t)U32((p) + 4) << 32)
    g_assert_cmpuint(U32(f + 4), ==, 32);
    g_assert_cmpuint(U32(f + 8), ==, len);
    g_assert_cmpuint(U32(f + 12), ==, 2);
    g_assert_cmpuint(U32(f + 16), ==, count);
    g_assert_cmpuint(U32(f + 20), ==, 16);
    g_assert_cmpuint(U32(f + 28), ==, 0);
    uint32_t  expect = 32 + count * 16;
    for (guint i=0; i<count; ++i)
    {
        const guint8*  e = f + 32 + i * 16;
        if (i) {
            g_assert_cmphex(U64(e - 16), <, U64(e));
        }
        g_assert_cmpuint(U32(e + 8), ==, expect);   // packed, in index order
        g_assert_cmpuint(U16(e + 14), ==, 0);
        const guint8*  rec = f + U32(e + 8);
        g_assert_cmpmem(rec, 4, "NTWV", 4);
        g_assert_cmpuint(U16(e + 12), ==, 12 + U16(rec + 5));
        expect += U16(e + 12);
    }
    g_assert_cmpuint(expect, ==, len);
    g_assert_cmphex(U64(f + 32), ==, 0);
    g_assert_cmphex(U64(f + 32 + 16), ==, 1);
    g_assert_cmpmem(f + U32(f + 32 + 16 + 8), n, r3, n);
    g_assert_cmphex(U64(f + 32 + (count - 1) * 16), ==, G_GUINT64_CONSTANT(0xffffffffffffffff));

    // read back: the same entries
    db = gpod_wavedb_open(mnt, NULL);
    g_assert_cmpuint(gpod_wavedb_count(db), ==, count);
    for (guint i=0; i<count; ++i) {
        const struct gpod_wavedb_entry*  e = gpod_wavedb_at(db, i);
        g_assert_cmphex(e->dbid, ==, U64(f + 32 + i * 16));
        size_t  rn;
        g_assert_nonnull(gpod_wavedb_record(db, e, &rn, NULL));
    }
    gpod_wavedb_close(db);

    g_free(r3);
    g_free(f);
    g_rand_free(rnd);
    _rm_mnt(mnt);
}

static void  test_empty(void)
{
    char*  mnt = _mnt();
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, NULL);
    g_assert_false(gpod_wavedb_exists(mnt));

    // nothing to write: no file, no directory
    g_assert_cmpint(gpod_wavedb_commit(db, NULL), ==, 0);
    g_assert_false(gpod_wavedb_exists(mnt));

    // the last entry dropped: header alone
    size_t  n;
    guint8*  r = _record(5, &n);
    g_assert_cmpint(gpod_wavedb_put(db, 7, r, n), ==, 0);
    g_assert_cmpint(gpod_wavedb_commit(db, NULL), ==, 0);
    g_assert_true(gpod_wavedb_drop(db, 7));
    g_assert_cmpint(gpod_wavedb_commit(db, NULL), ==, 0);
    gpod_wavedb_close(db);
    g_assert_true(gpod_wavedb_exists(mnt));

    gsize  len = 0;
    guint8*  file = _get_file(mnt, GPOD_WAVEDB_FILE, &len);
    GByteArray*  want = g_byte_array_new();
    _hex(want, "6d 68 77 64 20 00 00 00 20 00 00 00 02 00 00 00");
    _hex(want, "00 00 00 00 10 00 00 00 02 00 00 00 00 00 00 00");
    g_assert_cmpmem(file, len, want->data, want->len);

    // and it reads back as a valid, empty database
    char*  warn = NULL;
    db = gpod_wavedb_open(mnt, &warn);
    g_assert_null(warn);
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 0);
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 2);
    g_assert_false(gpod_wavedb_dirty(db));
    gpod_wavedb_close(db);

    g_byte_array_free(want, TRUE);
    g_free(file);
    g_free(r);
    _rm_mnt(mnt);
}

// a file that isn't a v2 database counts as empty, and the next write replaces it
static void  _rejected(const GByteArray* file_, const char* warn_has_)
{
    char*  mnt = _mnt();
    _put_file(mnt, GPOD_WAVEDB_FILE, file_->data, file_->len);

    char*  warn = NULL;
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, &warn);
    g_assert_nonnull(warn);
    if (strstr(warn, warn_has_) == NULL) {
        g_test_message("warning: %s", warn);
    }
    g_assert_nonnull(strstr(warn, warn_has_));
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 0);
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 0);
    g_assert_true(gpod_wavedb_dirty(db));

    g_assert_cmpint(gpod_wavedb_commit(db, NULL), ==, 0);
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 1);
    gpod_wavedb_close(db);

    gsize  len = 0;
    guint8*  f = _get_file(mnt, GPOD_WAVEDB_FILE, &len);
    g_assert_cmpuint(len, ==, 32);
    g_assert_cmpuint(f[12], ==, 2);
    g_assert_cmpuint(f[24], ==, 1);
    g_free(f);
    g_free(warn);
    _rm_mnt(mnt);
}

static void  test_bad_version(void)
{
    GByteArray*  ex = _example();
    ex->data[12] = 3;
    _rejected(ex, "version 3, not 2");
    ex->data[12] = 1;
    _rejected(ex, "version 1, not 2");
    g_byte_array_free(ex, TRUE);
}

static void  test_broken(void)
{
    GByteArray*  ex = _example();

    ex->data[0] = 'x';
    _rejected(ex, "not a WaveformDB");
    ex->data[0] = 'm';

    ex->data[8] = 0xf1;   // total_len
    _rejected(ex, "total_len");
    ex->data[8] = 0xf0;

    ex->data[20] = 8;     // entry_size
    _rejected(ex, "entry_size");
    ex->data[20] = 16;

    // the two entries swapped: not sorted
    guint8  tmp[16];
    memcpy(tmp, ex->data + 32, 16);
    memcpy(ex->data + 32, ex->data + 48, 16);
    memcpy(ex->data + 48, tmp, 16);
    _rejected(ex, "not in dbid order");
    memcpy(ex->data + 48, ex->data + 32, 16);
    _rejected(ex, "not in dbid order");   // the same dbid twice

    GByteArray*  shrt = g_byte_array_new();
    g_byte_array_append(shrt, ex->data, 20);
    _rejected(shrt, "short header");
    g_byte_array_free(shrt, TRUE);

    g_byte_array_free(ex, TRUE);
}

// one record broken: its entry alone is bad
static void  test_bad_record(void)
{
    char*  mnt = _mnt();
    GByteArray*  ex = _example();
    ex->data[0x40 + 12 + 100] = 13;          // bar above half_height
    ex->data[0x38] = 0xf0; ex->data[0x39] = 0x01;  // record 2 at 0x1f0: past the end
    _put_file(mnt, GPOD_WAVEDB_FILE, ex->data, ex->len);

    char*  warn = NULL;
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, &warn);
    g_assert_null(warn);
    g_assert_false(gpod_wavedb_dirty(db));
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 2);

    size_t  n;
    const char*  why = NULL;
    g_assert_null(gpod_wavedb_record(db, gpod_wavedb_at(db, 0), &n, &why));
    g_assert_cmpstr(why, ==, "bar outside 1..half_height");
    g_assert_null(gpod_wavedb_record(db, gpod_wavedb_at(db, 1), &n, &why));
    g_assert_cmpstr(why, ==, "record outside the file");
    gpod_wavedb_close(db);

    g_byte_array_free(ex, TRUE);
    _rm_mnt(mnt);
}

static void  test_put_rejects(void)
{
    char*  mnt = _mnt();
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, NULL);
    size_t  n;
    guint8*  r = _record(3, &n);

    g_assert_cmpint(gpod_wavedb_put(db, 1, r, n - 1), ==, EINVAL);   // size isn't 12 + bars
    r[12] = 0;
    g_assert_cmpint(gpod_wavedb_put(db, 1, r, n), ==, EINVAL);       // bar 0
    r[12] = 13;
    g_assert_cmpint(gpod_wavedb_put(db, 1, r, n), ==, EINVAL);       // bar above half_height
    r[12] = 3;
    r[4] = 2;
    g_assert_cmpint(gpod_wavedb_put(db, 1, r, n), ==, EINVAL);       // NTWV v2
    r[4] = 1;
    g_assert_cmpint(gpod_wavedb_put(db, 1, r, n), ==, 0);

    guint8*  big = g_malloc(12 + 513);
    memcpy(big, r, 12);
    big[5] = 513 & 0xff;
    big[6] = 513 >> 8;
    memset(big + 12, 1, 513);
    g_assert_cmpint(gpod_wavedb_put(db, 2, big, 12 + 513), ==, EINVAL);  // more than 512 bars
    g_free(big);
    g_assert_null(gpod_wavedb_find(db, 2));

    // 65535 entries at most
    for (uint64_t d=2; d<=GPOD_WAVEDB_MAX_ENTRIES; ++d) {
        g_assert_cmpint(gpod_wavedb_put(db, d, r, n), ==, 0);
    }
    g_assert_cmpuint(gpod_wavedb_count(db), ==, GPOD_WAVEDB_MAX_ENTRIES);
    g_assert_cmpint(gpod_wavedb_put(db, 0x10000, r, n), ==, ENOSPC);
    g_assert_cmpint(gpod_wavedb_put(db, 7, r, n), ==, 0);   // replacing is fine

    gpod_wavedb_close(db);
    g_free(r);
    _rm_mnt(mnt);
}

static void  test_v1_leftovers(void)
{
    char*  mnt = _mnt();

    // a v1 index (64 byte mhwd, version 1), its data files, and files not v1's
    guint8  v1[64] = { 'm', 'h', 'w', 'd', 64, 0, 0, 0, 64, 0, 0, 0, 1, 0, 0, 0 };
    v1[24] = 9;  // generation
    _put_file(mnt, GPOD_WAVEDB_FILE, v1, sizeof(v1));
    const guint8  junk[216] = { 0 };
    _put_file(mnt, "W1.wvd", junk, sizeof(junk));
    _put_file(mnt, "W12.wvd", junk, sizeof(junk));
    _put_file(mnt, "W1.wvd.bak", junk, 1);
    _put_file(mnt, "Wx.wvd", junk, 1);
    _put_file(mnt, "notes.txt", junk, 1);

    char*  warn = NULL;
    struct gpod_wavedb*  db = gpod_wavedb_open(mnt, &warn);
    g_assert_nonnull(warn);
    g_assert_nonnull(strstr(warn, "version 1, not 2"));
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 0);
    g_assert_true(gpod_wavedb_dirty(db));

    size_t  n;
    guint8*  r = _record(3, &n);
    g_assert_cmpint(gpod_wavedb_put(db, DBID_A, r, n), ==, 0);
    g_assert_cmpint(gpod_wavedb_commit(db, NULL), ==, 0);
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 1);   // v1's doesn't count
    gpod_wavedb_close(db);

    g_assert_false(_there(mnt, "W1.wvd"));
    g_assert_false(_there(mnt, "W12.wvd"));
    g_assert_true(_there(mnt, "W1.wvd.bak"));
    g_assert_true(_there(mnt, "Wx.wvd"));
    g_assert_true(_there(mnt, "notes.txt"));

    db = gpod_wavedb_open(mnt, &warn);
    g_assert_null(warn);
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 1);
    gpod_wavedb_close(db);

    // v1 data files alone, a v2 database there: the next write still goes
    _put_file(mnt, "W3.wvd", junk, sizeof(junk));
    db = gpod_wavedb_open(mnt, &warn);
    g_assert_null(warn);
    g_assert_true(gpod_wavedb_dirty(db));
    g_assert_cmpint(gpod_wavedb_commit(db, NULL), ==, 0);
    g_assert_cmpuint(gpod_wavedb_generation(db), ==, 2);
    g_assert_cmpuint(gpod_wavedb_count(db), ==, 1);
    gpod_wavedb_close(db);
    g_assert_false(_there(mnt, "W3.wvd"));

    g_free(r);
    _rm_mnt(mnt);
}

static void  test_music_only(void)
{
    g_assert_true(gpod_wave_music(ITDB_MEDIATYPE_AUDIO));
    g_assert_false(gpod_wave_music(0));

    // what gpod-cp makes: -m podcast, -m audiobook, a video
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_PODCAST));
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_AUDIOBOOK));
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_MOVIE));
    // and as iTunes marks them: audio plus the kind
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_AUDIO | ITDB_MEDIATYPE_PODCAST));
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_AUDIO | ITDB_MEDIATYPE_AUDIOBOOK));
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_MUSICVIDEO));
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_AUDIO | ITDB_MEDIATYPE_MUSICVIDEO));
    g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_MOVIE | ITDB_MEDIATYPE_PODCAST));

    // each of the spec's excluded bits, with audio
    const guint32  not_music[] = { 0x2, 0x4, 0x8, 0x20, 0x40, 0x4000, 0x8000, 0x10000, 0x100000, 0x200000, 0x400000 };
    guint32  all = 0;
    for (unsigned i=0; i<G_N_ELEMENTS(not_music); ++i) {
        g_assert_false(gpod_wave_music(ITDB_MEDIATYPE_AUDIO | not_music[i]));
        all |= not_music[i];
    }
    g_assert_cmphex(all, ==, GPOD_WAVE_NOT_MUSIC);
    g_assert_cmphex(GPOD_WAVE_NOT_MUSIC, ==, ITDB_MEDIATYPE_MOVIE | ITDB_MEDIATYPE_PODCAST | ITDB_MEDIATYPE_AUDIOBOOK |
                    ITDB_MEDIATYPE_MUSICVIDEO | ITDB_MEDIATYPE_TVSHOW | ITDB_MEDIATYPE_RINGTONE | ITDB_MEDIATYPE_RENTAL |
                    ITDB_MEDIATYPE_ITUNES_EXTRA | ITDB_MEDIATYPE_MEMO | ITDB_MEDIATYPE_ITUNES_U | ITDB_MEDIATYPE_EPUB_BOOK);
}


int  main(int argc, char* argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/wavedb/spec-example/write", test_spec_example_write);
    g_test_add_func("/wavedb/spec-example/read", test_spec_example_read);
    g_test_add_func("/wavedb/sorted", test_sorted);
    g_test_add_func("/wavedb/empty", test_empty);
    g_test_add_func("/wavedb/bad-version", test_bad_version);
    g_test_add_func("/wavedb/broken", test_broken);
    g_test_add_func("/wavedb/bad-record", test_bad_record);
    g_test_add_func("/wavedb/put-rejects", test_put_rejects);
    g_test_add_func("/wavedb/v1-leftovers", test_v1_leftovers);
    g_test_add_func("/waveform/music-only", test_music_only);
    return g_test_run();
}
