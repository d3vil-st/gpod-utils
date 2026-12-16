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


#include "gpod-signal.h"

#include <sys/types.h>
#include <sys/statvfs.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>

volatile sig_atomic_t  gpod_signal = 0;
volatile sig_atomic_t  gpod_stop = 0;

static bool  graceful = true;

/* the files a signal ending the process deletes: fixed buffers, so that the
 * handler only reads memory that stays (unlink() is async-signal-safe)
 */
#define GPOD_TMPFILES  256
static struct {
    volatile sig_atomic_t  used;
    char  path[PATH_MAX];
} tmpfiles[GPOD_TMPFILES];
static GMutex  tmpfiles_lck;


static void  _say(const char* msg_)
{
    if (write(STDERR_FILENO, msg_, strlen(msg_)) < 0) {
        // nothing to do
    }
}

static void  _sighandler(const int sig_)
{
    if (graceful && !gpod_stop) {
        gpod_signal = sig_;
        gpod_stop = 1;
        _say("\nstopping: finishing the tracks in hand, then saving (again to quit now)\n");
        return;
    }

    gpod_signal = sig_;
    gpod_stop = 1;
    for (unsigned i=0; i<GPOD_TMPFILES; ++i) {
        if (tmpfiles[i].used) {
            unlink(tmpfiles[i].path);
        }
    }
    if (graceful) {
        _say("\nstopped at once: what was saved stays\n");
    }

    /* the process ends by the signal: blocked while in here, it is delivered
     * with the default action as the handler returns
     */
    struct sigaction  act;
    memset(&act, 0, sizeof(act));
    act.sa_handler = SIG_DFL;
    sigemptyset(&act.sa_mask);
    sigaction(sig_, &act, NULL);
    raise(sig_);
}

void  gpod_signals_init(bool graceful_)
{
    graceful = graceful_;

    struct sigaction  act;
    memset(&act, 0, sizeof(act));
    act.sa_handler = _sighandler;
    // the I/O of the items in hand carries on
    act.sa_flags = SA_RESTART;

    const int   sigs[] = { SIGINT, SIGTERM, SIGHUP, -1 };
    sigemptyset(&act.sa_mask);
    for (const int* p=sigs; *p != -1; ++p) {
        sigaddset(&act.sa_mask, *p);
    }
    for (const int* p=sigs; *p != -1; ++p) {
        sigaction(*p, &act, NULL);
    }
}


void  gpod_tmpfile_add(const char* path_)
{
    if (path_ == NULL || strlen(path_) >= PATH_MAX) {
        return;
    }
    g_mutex_lock(&tmpfiles_lck);
    for (unsigned i=0; i<GPOD_TMPFILES; ++i) {
        if (!tmpfiles[i].used) {
            strcpy(tmpfiles[i].path, path_);
            tmpfiles[i].used = 1;
            break;
        }
    }
    g_mutex_unlock(&tmpfiles_lck);
}

void  gpod_tmpfile_remove(const char* path_)
{
    if (path_ == NULL) {
        return;
    }
    g_mutex_lock(&tmpfiles_lck);
    for (unsigned i=0; i<GPOD_TMPFILES; ++i) {
        if (tmpfiles[i].used && strcmp(tmpfiles[i].path, path_) == 0) {
            tmpfiles[i].used = 0;
            break;
        }
    }
    g_mutex_unlock(&tmpfiles_lck);
}


int  gpod_stopped(unsigned done_, unsigned total_, const char* save_err_)
{
    if (save_err_ == NULL) {
        g_print("stopped: interrupted by signal, %u of %u done, saved\n", done_, total_);
    }
    else {
        // one line, whatever the error says
        char*  err = g_strdup(*save_err_ ? save_err_ : "<unknown error>");
        for (char* p=err; *p; ++p) {
            if (*p == '\n' || *p == '\r') {
                *p = ' ';
            }
        }
        g_strchomp(err);
        g_print("stopped: interrupted by signal, %u of %u done, save failed: %s\n", done_, total_, err);
        g_free(err);
    }
    return GPOD_EXIT_STOPPED;
}


static void  _readonly(const char* tool_, const char* path_)
{
    if (tool_)  g_printerr("%s: %s is mounted read-only (not cleanly unmounted? run fsck)\n", tool_, path_);
}

bool  gpod_writable(const char* tool_, const char* path_)
{
    struct statvfs  sv;
    if (statvfs(path_, &sv) == 0 && (sv.f_flag & ST_RDONLY)) {
        _readonly(tool_, path_);
        return false;
    }

    // where the iTunesDB is written: its directory on the iPod, else path_'s
    char*  dir = NULL;
    if (g_file_test(path_, G_FILE_TEST_IS_DIR)) {
        dir = g_build_filename(path_, "iPod_Control", "iTunes", NULL);
        if (!g_file_test(dir, G_FILE_TEST_IS_DIR)) {
            g_free(dir);
            dir = g_strdup(path_);
        }
    }
    else {
        dir = g_path_get_dirname(path_);
    }

    bool  ret = true;
    if (access(dir, W_OK) < 0 && errno != ENOENT) {
        if (errno == EROFS) {
            _readonly(tool_, path_);
        }
        else if (tool_) {
            g_printerr("%s: cannot write to %s - %s\n", tool_, dir, strerror(errno));
        }
        ret = false;
    }
    g_free(dir);
    return ret;
}
