#!/bin/sh
#
# WaveformDB v2 through the tools, on a fake iPod (gpod-cp -I) in a temporary
# directory: gpod-cp -G (music only, never replacing, -r dropping the old
# entry), gpod-verify -w/-G/-d, gpod-rm, and a file that isn't a v2 WaveformDB
# counting as empty.  Then gpod-verify -G and -c saving every -n tracks, a run
# killed or stopped (SIGINT) keeping what was saved, and a rerun doing only the
# rest.
#
# Needs the ffmpeg command (for test audio) and python3 (to read the files);
# skipped without them.  Never touches a real iPod: every tool gets -M.

srcdir=$(cd "$(dirname "$0")" && pwd)
bin=${GPOD_TEST_BIN:-$srcdir}

command -v ffmpeg >/dev/null 2>&1 || { echo "SKIP: no ffmpeg command"; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: no python3"; exit 77; }
for t in gpod-cp gpod-rm gpod-verify; do
    [ -x "$bin/$t" ] || { echo "SKIP: no $bin/$t"; exit 77; }
done

M=$(mktemp -d "${TMPDIR:-/tmp}/test-wavedb-tools.XXXXXX") || exit 99
A=$(mktemp -d "${TMPDIR:-/tmp}/test-wavedb-audio.XXXXXX") || exit 99
M2=$(mktemp -d "${TMPDIR:-/tmp}/test-wavedb-resume.XXXXXX") || exit 99
pid=
trap '[ -n "$pid" ] && kill -9 $pid 2>/dev/null; rm -rf "$M" "$A" "$M2"' EXIT
# a tool without -M would go here, not to a real iPod
IPOD_MOUNT_POINT=$M/none
export IPOD_MOUNT_POINT

W=$M/iPod_Control/Waveforms
fails=0

ok()   { echo "ok   - $*"; }
fail() { echo "FAIL - $*"; fails=$((fails + 1)); }

# expect <what> <pattern> <output>
expect() {
    if printf '%s\n' "$3" | grep -q -- "$2"; then ok "$1"; else fail "$1: no '$2' in:"; printf '%s\n' "$3" | sed 's/^/    /'; fi
}

# the WaveformDB (of the iPod at $1, default $M), checked as the spec says;
# prints "<entries> <generation>"
wavedb() {
    python3 -I - "${1:-$M}/iPod_Control/Waveforms/WaveformDB" <<'EOF'
import struct, sys
b = open(sys.argv[1], 'rb').read()
tag, hl, total, ver, n, es, gen, res = struct.unpack_from('<4s7I', b)
assert tag == b'mhwd' and hl == 32 and total == len(b) and ver == 2 and es == 16 and res == 0, 'header'
end = hl + n * es
prev, at = -1, end
for i in range(n):
    dbid, off, size, r = struct.unpack_from('<QIHH', b, hl + i * es)
    assert dbid > prev and r == 0, 'index order'
    assert off == at and off + size <= total, 'packed records'
    rec = b[off:off + size]
    bars, half = struct.unpack_from('<HB', rec, 5)
    assert rec[:5] == b'NTWV\x01' and size == 12 + bars and all(1 <= v <= half for v in rec[12:]), 'NTWV v1'
    prev, at = dbid, at + size
assert at == total, 'nothing after the records'
print(n, gen)
EOF
}

tone() {  # tone <file> <freq> <title> [seconds]
    ffmpeg -nostdin -v error -y -f lavfi -i "sine=frequency=$2:duration=${4:-6}" -ac 2 -c:a libmp3lame -b:a 128k \
        -metadata title="$3" -metadata artist="Test" -metadata album="Tones" "$1" || exit 99
}

tone "$A/music1.mp3" 440 "One"
tone "$A/music2.mp3" 660 "Two"
tone "$A/pod.mp3" 880 "Episode"
tone "$A/music1b.mp3" 550 "One" 8

# 1. gpod-cp -G: a waveform for each music track
out=$("$bin/gpod-cp" -M "$M" -I -G "$A/music1.mp3" "$A/music2.mp3" 2>&1)
expect "gpod-cp -G: summary" "waveforms: 2 written, 0 unchanged, 0 skipped, 0 deleted" "$out"
expect "gpod-cp -G: 2 entries, generation 1" "^2 1$" "$(wavedb)"

# 2. a podcast gets none
out=$("$bin/gpod-cp" -M "$M" -G -m podcast "$A/pod.mp3" 2>&1)
expect "gpod-cp -G -m podcast: none written" "waveforms: 0 written" "$out"
expect "gpod-cp -G -m podcast: still 2 entries" "^2 " "$(wavedb)"
out=$("$bin/gpod-verify" -M "$M" -w 2>&1)
expect "gpod-verify -w: all ok, the podcast not counted" "waveforms: 2 entries, 2 ok, 0 invalid, 0 orphaned; 0 of 2 tracks without one" "$out"

# 3. a duplicate is never replaced; -r replacing a track drops its entry
out=$("$bin/gpod-cp" -M "$M" -G "$A/music2.mp3" 2>&1)
expect "gpod-cp -G duplicate: nothing written" "waveforms: 0 written, 0 unchanged, 0 skipped, 0 deleted" "$out"
out=$("$bin/gpod-cp" -M "$M" -G "$A/music1b.mp3" 2>&1)
expect "gpod-cp -G -r: old entry deleted, new one written" "waveforms: 1 written, 0 unchanged, 0 skipped, 1 deleted" "$out"
expect "gpod-cp -G -r: 2 entries" "^2 " "$(wavedb)"
out=$("$bin/gpod-verify" -M "$M" -w 2>&1)
expect "gpod-verify -w after -r: the new track's duration" "ok      204x±12 8[0-9][0-9][0-9]ms" "$out"

# 4. a track turned podcast in the iTunesDB: -w flags it, -G drops it
python3 -I - "$M/iPod_Control/iTunes/iTunesDB" <<'EOF' || exit 99
import struct, sys
p = sys.argv[1]
b = bytearray(open(p, 'rb').read())
i = b.find(b'mhit')
while i >= 0:
    hl, = struct.unpack_from('<I', b, i + 4)
    mt, = struct.unpack_from('<I', b, i + 208)
    if mt == 1:                                  # the first music track
        struct.pack_into('<I', b, i + 208, 1 | 4)  # audio | podcast
        break
    i = b.find(b'mhit', i + hl)
open(p, 'wb').write(b)
EOF
out=$("$bin/gpod-verify" -M "$M" -w 2>&1)
expect "gpod-verify -w: a non-music entry flagged" "INVALID .* - not music (mediatype 0x5)" "$out"
expect "gpod-verify -w: summary" "waveforms: 2 entries, 1 ok, 1 invalid, 0 orphaned; 0 of 1 tracks without one" "$out"
out=$("$bin/gpod-verify" -M "$M" -G 2>&1)
expect "gpod-verify -G: the non-music entry deleted" "waveform: deleted dbid 0x[0-9a-f]*: not music" "$out"
expect "gpod-verify -G: summary" "waveforms: 0 written, 1 unchanged, 0 skipped, 1 deleted" "$out"
expect "gpod-verify -G: 1 entry" "^1 " "$(wavedb)"

# 5. a broken record is made again; a lost one made anew
python3 -I - "$W/WaveformDB" <<'EOF' || exit 99
import struct, sys
p = sys.argv[1]
b = bytearray(open(p, 'rb').read())
off, = struct.unpack_from('<I', b, 32 + 8)
b[off + 12] = 0                                  # a bar of 0
open(p, 'wb').write(b)
EOF
out=$("$bin/gpod-verify" -M "$M" -w 2>&1)
expect "gpod-verify -w: a broken record" "INVALID .* - bar outside 1..half_height" "$out"
out=$("$bin/gpod-verify" -M "$M" -G 2>&1)
expect "gpod-verify -G: the broken record made again" "waveform: skipped .*: bar outside 1..half_height, making it again" "$out"
expect "gpod-verify -G: summary" "waveforms: 1 written, 0 unchanged, 1 skipped, 0 deleted" "$out"
gen_before=$(wavedb | cut -d' ' -f2)
out=$("$bin/gpod-verify" -M "$M" -G 2>&1)
expect "gpod-verify -G again: nothing to do" "waveforms: 0 written, 1 unchanged, 0 skipped, 0 deleted" "$out"
expect "gpod-verify -G again: nothing written" " $gen_before$" "$(wavedb)"

# 6. a file that isn't a v2 WaveformDB counts as empty; -G makes it anew
python3 -I -c 'import struct,sys; open(sys.argv[1],"wb").write(struct.pack("<4s7I", b"mhwd", 32, 32, 3, 0, 16, 5, 0))' "$W/WaveformDB"
cp "$W/WaveformDB" "$A/WaveformDB.v3"
out=$("$bin/gpod-verify" -M "$M" -w 2>&1)
expect "gpod-verify -w: another version counts as empty" "version 3, not 2, counted as empty" "$out"
expect "gpod-verify -w: no entries" "waveforms: 0 entries, 0 ok, 0 invalid, 0 orphaned; 1 of 1 tracks without one" "$out"
cmp -s "$W/WaveformDB" "$A/WaveformDB.v3" && ok "gpod-verify -w writes nothing" || fail "gpod-verify -w changed the WaveformDB"
out=$("$bin/gpod-verify" -M "$M" -G 2>&1)
expect "gpod-verify -G over another version: made anew" "waveforms: 1 written, 0 unchanged, 0 skipped, 0 deleted" "$out"
expect "gpod-verify -G over another version: v2, generation 1" "^1 1$" "$(wavedb)"

# 7. gpod-rm drops the entry; gpod-verify -d drops orphans
out=$("$bin/gpod-verify" -M "$M" -w 2>&1)
path=$(printf '%s\n' "$out" | sed -n 's/^0x.* ok .* \(\/iPod_Control\/[^ ]*\).*/\1/p' | head -n 1)
[ -n "$path" ] || { fail "no track path from -w"; path=/none; }
"$bin/gpod-rm" -M "$M" "$path" >/dev/null 2>&1
expect "gpod-rm: entry dropped" "^0 " "$(wavedb)"

"$bin/gpod-cp" -M "$M" -G "$A/music1.mp3" >/dev/null 2>&1
expect "gpod-cp -G: one entry again" "^1 " "$(wavedb)"
out=$("$bin/gpod-verify" -M "$M" -w 2>&1)
path=$(printf '%s\n' "$out" | sed -n 's/^0x.* ok .* \(\/iPod_Control\/[^ ]*\).*/\1/p' | head -n 1)
rm -f "$M$path"
out=$("$bin/gpod-verify" -M "$M" -d 2>&1)
expect "gpod-verify -d: the orphan entry deleted" "waveform: deleted dbid 0x" "$out"
expect "gpod-verify -d: summary" "waveforms: 0 written, 0 unchanged, 0 skipped, 1 deleted" "$out"
expect "gpod-verify -d: empty database, header alone" "^0 " "$(wavedb)"
[ "$(wc -c < "$W/WaveformDB")" -eq 32 ] && ok "empty database is 32 bytes" || fail "empty database isn't 32 bytes"
[ ! -e "$W/WaveformDB.tmp" ] && ok "no WaveformDB.tmp left" || fail "WaveformDB.tmp left"

# 8. gpod-verify -G and -c save every -n tracks: killed, a run keeps what was
# saved, stopped (SIGINT) it saves all it did, and a rerun does only the rest.
# One track's file is a FIFO nobody writes: the thread on it waits in its open,
# the other thread (-T 2) does the 7 other tracks, so the run is cut after them.
for i in 1 2 3 4 5 6 7 8; do
    tone "$A/r$i.mp3" $((300 + i * 70)) "R$i" 4
done
"$bin/gpod-cp" -M "$M2" -I "$A"/r?.mp3 >/dev/null 2>&1   # no -G: no waveforms
held=$(ls "$M2"/iPod_Control/Music/*/* | head -n 1)
[ -n "$held" ] || { fail "no track on the second iPod"; held=$M2/none; }

fifo_on()  { mv "$held" "$A/held" && mkfifo "$held"; }
fifo_off() { rm -f "$held"; mv "$A/held" "$held"; }
# the thread waiting on the FIFO (if one still is) reads an empty file
fifo_release() {
    python3 -I -c 'import os, sys
try: os.close(os.open(sys.argv[1], os.O_WRONLY | os.O_NONBLOCK))
except OSError: pass' "$held"
}
# waitfor <seconds> <command...>: until the command succeeds; 1 if it never did
waitfor() {
    n=$(($1 * 10)); shift
    until "$@" >/dev/null 2>&1; do
        n=$((n - 1)); [ "$n" -gt 0 ] || return 1
        sleep 0.1
    done
}
# bg <output file> <options...>: gpod-verify on the second iPod in the
# background, as $pid; finish waits for it (killing it after 30s), killed
# kills it
bg() { f=$1; shift; "$bin/gpod-verify" -M "$M2" "$@" >"$f" 2>&1 & pid=$!; }
finish() {
    ( sleep 30; kill -9 "$pid" ) >/dev/null 2>&1 &
    wd=$!
    wait "$pid" 2>/dev/null
    kill "$wd" 2>/dev/null
    pid=
}
killed() { kill -9 "$pid"; wait "$pid" 2>/dev/null; pid=; }

# the iTunesDB's checksums (gpod_saved_cksum(): the mhit's u32 at 196):
# "count" prints how many tracks have one, "zero" clears them all
cksums() {
    python3 -I - "$M2/iPod_Control/iTunes/iTunesDB" "$1" <<'EOF'
import struct, sys
p, what = sys.argv[1], sys.argv[2]
b = bytearray(open(p, 'rb').read())
n, i = 0, b.find(b'mhit')
while i >= 0:
    hl, = struct.unpack_from('<I', b, i + 4)
    n += struct.unpack_from('<I', b, i + 196)[0] != 0
    if what == 'zero':
        struct.pack_into('<I', b, i + 196, 0)
    i = b.find(b'mhit', i + hl)
if what == 'zero':
    open(p, 'wb').write(b)
print(n)
EOF
}
cksums_are() { [ "$(cksums count)" = "$1" ]; }

out=$("$bin/gpod-verify" -M "$M2" -G -n 0 2>&1)
[ $? -eq 2 ] && ok "gpod-verify -n 0: refused" || fail "gpod-verify -n 0 not refused: $out"

# -G killed after the save at 6: those 6 kept, the rerun makes the 2 left
fifo_on
bg "$A/out" -G -n 3 -T 2
waitfor 30 grep -q "generated 6 / 8.*, saved" "$A/out" || fail "gpod-verify -G -n 3: no save at 6"
killed
expect "gpod-verify -G -n 3: a save every 3, no ETA before 5 done" "waveforms: generated 3 / 8, saved" "$(cat "$A/out")"
expect "gpod-verify -G -n 3: an ETA at 6" "waveforms: generated 6 / 8, ETA [0-9]*s, saved" "$(cat "$A/out")"
expect "gpod-verify -G killed: the 6 saved kept" "^6 2$" "$(wavedb "$M2")"
fifo_off
out=$("$bin/gpod-verify" -M "$M2" -G -n 3 -T 2 2>&1)
expect "gpod-verify -G after a kill: only the 2 left made" "waveforms: 2 written, 6 unchanged, 0 skipped, 0 deleted" "$out"
expect "gpod-verify -G after a kill: 8 entries" "^8 3$" "$(wavedb "$M2")"

# -G stopped after the 7 others: all 7 saved, the rerun makes the last
rm -f "$M2/iPod_Control/Waveforms/WaveformDB"
fifo_on
bg "$A/out" -G -n 3 -T 2
waitfor 30 grep -q "generated 6 / 8.*, saved" "$A/out" || fail "gpod-verify -G -n 3: no save at 6"
sleep 1  # the 7th
kill -INT "$pid"
fifo_release
finish
out=$(cat "$A/out")
expect "gpod-verify -G stopped: says so" "stopping: finishing the tracks in hand" "$out"
expect "gpod-verify -G stopped: the FIFO skipped" "waveforms: 7 written, 0 unchanged, 1 skipped, 0 deleted" "$out"
expect "gpod-verify -G stopped: the 7 saved" "^7 3$" "$(wavedb "$M2")"
fifo_off
out=$("$bin/gpod-verify" -M "$M2" -G -n 3 -T 2 2>&1)
expect "gpod-verify -G after a stop: only the last made" "waveforms: 1 written, 7 unchanged, 0 skipped, 0 deleted" "$out"

# -c killed after the iTunesDB write at 6: those 6 kept, the rerun does the 2 left
cksums zero >/dev/null
fifo_on
bg "$A/out" -c -n 3 -T 2
waitfor 30 cksums_are 6 || fail "gpod-verify -c -n 3: no iTunesDB with 6 checksums"
killed
expect "gpod-verify -c -n 3: a save every 3, no ETA before 5 done" "checksumed 3 / 8, saving" "$(cat "$A/out")"
expect "gpod-verify -c -n 3: an ETA at 6" "checksumed 6 / 8, ETA [0-9]*s, saving" "$(cat "$A/out")"
expect "gpod-verify -c killed: the 6 saved kept" "^6$" "$(cksums count)"
fifo_off
out=$("$bin/gpod-verify" -M "$M2" -c -n 3 -T 2 2>&1)
expect "gpod-verify -c after a kill: only the 2 left" "checksuming 2 tracks over 2 threads" "$out"
expect "gpod-verify -c after a kill: 2 done" "checksumed 2 (" "$out"
expect "gpod-verify -c after a kill: 8 checksums" "^8$" "$(cksums count)"

# -c stopped after the 7 others: all 7 written, the rerun does the last
cksums zero >/dev/null
fifo_on
bg "$A/out" -c -n 3 -T 2
waitfor 30 cksums_are 6 || fail "gpod-verify -c -n 3: no iTunesDB with 6 checksums"
sleep 1  # the 7th
kill -INT "$pid"
fifo_release
finish
out=$(cat "$A/out")
expect "gpod-verify -c stopped: the iTunesDB written" "sync'ing iPod" "$out"
expect "gpod-verify -c stopped: says so" "checksumed 8 (.*) -- interrupted" "$out"
expect "gpod-verify -c stopped: the 7 saved" "^7$" "$(cksums count)"
fifo_off
out=$("$bin/gpod-verify" -M "$M2" -c -n 3 -T 2 2>&1)
expect "gpod-verify -c after a stop: only the last" "checksuming 1 tracks over 2 threads" "$out"
expect "gpod-verify -c after a stop: 8 checksums" "^8$" "$(cksums count)"

# the iTunesDB the saves wrote still has every track where it is
out=$("$bin/gpod-verify" -M "$M2" 2>&1)
expect "gpod-verify after the saves: all 8 tracks found" "total tracks=8  orphaned 0 .*removed 0 " "$out"

[ "$fails" -eq 0 ] && echo "all passed" || echo "$fails failed"
[ "$fails" -eq 0 ]
