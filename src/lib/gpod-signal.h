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

#ifndef GPOD_SIGNAL_H
#define GPOD_SIGNAL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <signal.h>
#include <stdbool.h>

/* Stopping a tool with a signal (SIGINT, SIGTERM, SIGHUP).
 *
 * The tools that write the iPod stop gracefully: the first signal sets
 * gpod_stop (gpod_signal says which one), the tool takes no new items, lets
 * those in hand (its threads' too) finish, writes what was done (the iTunesDB,
 * the WaveformDB), prints its usual summary and then, last, the line of
 * gpod_stopped(), and exits with GPOD_EXIT_STOPPED.  A second signal ends the
 * process at once, by that signal: what was written stays, the temporary
 * files registered with gpod_tmpfile_add() are deleted first.
 *
 * The read-only tools (gpod_signals_init(false)) end at the first signal, the
 * temporary files deleted the same way.
 */
extern volatile sig_atomic_t  gpod_signal;  // the signal that stopped the run, 0 if none
extern volatile sig_atomic_t  gpod_stop;    // stopping: take no new items

void  gpod_signals_init(bool graceful_);

/* A file that a signal ending the process deletes (a temporary file, a
 * partial output, a lock), until gpod_tmpfile_remove().  Best effort: a few
 * hundred at a time, more aren't kept.
 */
void  gpod_tmpfile_add(const char* path_);
void  gpod_tmpfile_remove(const char* path_);

/* The last line of a run stopped by a signal, on stdout, for the caller:
 *   stopped: interrupted by signal, <done> of <total> done, saved
 *   stopped: interrupted by signal, <done> of <total> done, save failed: <error>
 * save_err_ NULL if all that was done is written.  Returns GPOD_EXIT_STOPPED,
 * the exit status.
 */
#define GPOD_EXIT_STOPPED  130
int  gpod_stopped(unsigned done_, unsigned total_, const char* save_err_);

/* Before any work, for a tool that writes the iPod at path_ (its mount point,
 * or the iTunesDB file): false, with a message for tool_ on stderr, if it is
 * mounted read-only or the iTunesDB's directory can't be written.  tool_
 * NULL: no message.
 */
bool  gpod_writable(const char* tool_, const char* path_);

#ifdef __cplusplus
}
#endif

#endif
