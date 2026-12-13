#!/usr/bin/env bash
# Functional tests for ssdcachefs. Runs unprivileged (FUSE passthrough is then
# off, but all cache logic is the same). If the binary has CAP_SYS_ADMIN
# (e.g. via setcap), the same tests run with passthrough on.
#
# Usage: tests/run_tests.sh [path/to/ssdcachefs]
set -u
cd "$(dirname "$0")/.."
BIN=$(realpath "${1:-build/ssdcachefs}")
W=$PWD/.testwork
SRC=$W/src CACHE=$W/cache MNT=$W/mnt LOG=$W/fs.log
PID=
PASS=0 FAIL=0

say()  { printf '\n== %s\n' "$*"; }
ok()   { echo "  ok: $*"; PASS=$((PASS+1)); }
bad()  { echo "  FAIL: $*"; FAIL=$((FAIL+1)); }
check(){ local msg=$1; shift; if "$@"; then ok "$msg"; else bad "$msg"; fi; }
sum()  { sha256sum "$1" | cut -d' ' -f1; }
not()  { ! "$@"; }
same() { [ "$(sum "$1")" = "$(sum "$2")" ]; }
inohex(){ printf '%x' "$(stat -c %i "$1")"; }
count(){ grep -c -- "$1" "$LOG" || true; }
# The daemon must refuse to start: exit 1 quickly, without mounting.
refuses(){ local rc; timeout 5 "$BIN" --min-free 0 "$@" "$SRC" "$MNT" >"$W/err" 2>&1; rc=$?
           mountpoint -q "$MNT" && fusermount3 -uz "$MNT"; [ "$rc" = 1 ]; }
ncached(){ find "$CACHE/data" -type f | wc -l; }

start() {
    "$BIN" -vv --cache-dir "$CACHE" --cache-max-size 150M --min-free 0 --timeout 0 "$@" \
        "$SRC" "$MNT" >>"$LOG" 2>&1 &
    PID=$!
    for _ in $(seq 50); do mountpoint -q "$MNT" && return 0; sleep 0.1; done
    echo "mount failed"; cat "$LOG"; exit 1
}
stop() {
    fusermount3 -u "$MNT" 2>/dev/null || fusermount3 -uz "$MNT" 2>/dev/null
    wait "$PID" 2>/dev/null; PID=
}
cleanup() { [ -n "$PID" ] && { kill "$PID" 2>/dev/null; fusermount3 -uz "$MNT" 2>/dev/null; }; }
trap cleanup EXIT

mountpoint -q "$MNT" 2>/dev/null && fusermount3 -uz "$MNT"
rm -rf "$W"; mkdir -p "$SRC/sub" "$CACHE" "$MNT"
for f in a b c; do head -c 64M /dev/urandom >"$SRC/$f.bin"; done
head -c 130M /dev/urandom >"$SRC/d.bin"
head -c 200M /dev/urandom >"$SRC/big.bin"
ln -s ../a.bin "$SRC/sub/link"
: >"$LOG"

start
say "passthrough mode"
grep 'passthrough:' "$LOG" | sed 's/^/  /'
PT=; grep -q 'passthrough: on' "$LOG" && PT=1

say "first read copies to the cache"
check "a.bin content matches"        same "$SRC/a.bin" "$MNT/a.bin"
check "one miss logged"              [ "$(count "miss: ino $(inohex "$SRC/a.bin")")" = 1 ]
check "one file in cache"            [ "$(ncached)" = 1 ]
check "cache file has xattrs"        getfattr -n user.ssdcachefs.src_size "$CACHE/data/$(inohex "$SRC/a.bin")" >/dev/null 2>&1

say "second read is a hit"
check "a.bin content matches"        same "$SRC/a.bin" "$MNT/a.bin"
check "hit logged"                   [ "$(count "hit: ino $(inohex "$SRC/a.bin")")" = 1 ]

say "relative symlink resolves inside the mount"
check "readlink"                     [ "$(readlink "$MNT/sub/link")" = ../a.bin ]
check "content via symlink"          same "$SRC/a.bin" "$MNT/sub/link"
check "served from cache"            [ "$(count "hit: ino $(inohex "$SRC/a.bin")")" = 2 ]

say "cache survives a restart"
stop; start
check "entry loaded at startup"      grep -q 'cache: .* 1 files' "$LOG"
check "a.bin content matches"        same "$SRC/a.bin" "$MNT/a.bin"
check "hit, no new miss"             [ "$(count "miss: ino $(inohex "$SRC/a.bin")")" = 1 ]

say "concurrent opens of an uncached file copy it once"
stop; start --test-copy-delay-ms 500
B=$(inohex "$SRC/b.bin")
READERS=()
for i in 1 2 3; do ( sum "$MNT/b.bin" >"$W/s$i" ) & READERS+=($!); done
wait "${READERS[@]}"   # not a bare `wait`: that would also wait for the daemon
check "all readers saw correct data" [ "$(cat "$W/s1" "$W/s2" "$W/s3" | sort -u)" = "$(sum "$SRC/b.bin")" ]
check "exactly one copy"             [ "$(count "miss: ino $B")" = 1 ]
stop; start

say "LRU eviction; open files keep working"
A=$(inohex "$SRC/a.bin") C=$(inohex "$SRC/c.bin")
exec 3<"$MNT/a.bin"                 # a is now most recent, b least
cat "$MNT/b.bin" >/dev/null         # b most recent, a least
cat "$MNT/c.bin" >/dev/null         # needs room: evicts a
check "a evicted"                    grep -q "evict: ino $A " "$LOG"
check "b kept"                       [ -f "$CACHE/data/$B" ]
check "c cached"                     [ -f "$CACHE/data/$C" ]
check "open fd on evicted a still reads" [ "$(sha256sum <&3 | cut -d' ' -f1)" = "$(sum "$SRC/a.bin")" ]
exec 3<&-
check "cache within limit"           [ "$(du -cb "$CACHE"/data/* | tail -1 | cut -f1)" -le $((150*1024*1024)) ]

say "file larger than the cache is read from the source"
check "big.bin content matches"      same "$SRC/big.bin" "$MNT/big.bin"
check "bypass logged"                grep -q "bypass: ino $(inohex "$SRC/big.bin") .*larger" "$LOG"

say "write through the mount drops the cached copy"
echo appended >>"$MNT/b.bin"
check "b evicted"                    [ ! -f "$CACHE/data/$B" ]
check "new b content"                same "$SRC/b.bin" "$MNT/b.bin"
check "new b recached"               [ -f "$CACHE/data/$B" ]

say "change made directly on the source is detected"
printf 'XXXX' | dd of="$SRC/c.bin" bs=1 seek=1000 conv=notrunc status=none
check "new c content"                same "$SRC/c.bin" "$MNT/c.bin"
check "source change logged"         grep -q "evict: ino $C .*source changed" "$LOG"

say "source changes while an old reader holds the cached copy"
cat "$MNT/c.bin" >/dev/null                       # c cached and valid
exec 4<"$MNT/c.bin"                               # old reader keeps the copy open
if [ -n "$PT" ]; then
    # The kernel forces every open to share the open backing file (the old
    # SSD copy), so opens it cannot serve correctly must be refused.
    check "write refused while copy is open" not sh -c "echo more >>'$MNT/c.bin'" 2>/dev/null
    check "write refusal logged"     grep -q "refused: ino $C opened for write" "$LOG"
    printf 'YYYY' | dd of="$SRC/c.bin" bs=1 seek=2000 conv=notrunc status=none
    check "stale open refused, not served" not sh -c "cat '$MNT/c.bin' >/dev/null 2>&1"
    check "stale refusal logged"     grep -q "refused: ino $C changed while an older" "$LOG"
    check "old reader still works"   [ "$(head -c 1000 <&4 | wc -c)" = 1000 ]
else
    printf 'YYYY' | dd of="$SRC/c.bin" bs=1 seek=2000 conv=notrunc status=none
    check "new reader sees direct source change" same "$SRC/c.bin" "$MNT/c.bin"
fi
exec 4<&-
echo more >>"$MNT/c.bin"
check "after close: write works"     [ "$(tail -c 5 "$SRC/c.bin")" = more ]
check "after close: fresh copy served" same "$SRC/c.bin" "$MNT/c.bin"
check "after close: cache has new c" [ "$(stat -c %s "$CACHE/data/$C")" = "$(stat -c %s "$SRC/c.bin")" ]

say "writing to an uncached file that is open for reading"
exec 4<"$MNT/big.bin"                             # bypass: backing is the source
echo tail >>"$MNT/big.bin"
check "write succeeds"               [ "$(tail -c 5 "$SRC/big.bin")" = tail ]
check "another reader sees it"       same "$SRC/big.bin" "$MNT/big.bin"
exec 4<&-
echo hi >"$MNT/wo.txt"                            # create opens write-only
exec 5>>"$MNT/wo.txt"                             # keep a write-only handle open
check "reader works while writer open" [ "$(cat "$MNT/wo.txt")" = hi ]
exec 5>&-
rm "$MNT/wo.txt"

say "namespace operations"
mkdir "$MNT/newdir" && echo hi >"$MNT/newdir/f" && mv "$MNT/newdir/f" "$MNT/newdir/g"
check "create/rename"                [ "$(cat "$SRC/newdir/g")" = hi ]
ln -s g "$MNT/newdir/l"
check "symlink create"               [ "$(readlink "$SRC/newdir/l")" = g ]
rm "$MNT/newdir/g" "$MNT/newdir/l" && rmdir "$MNT/newdir"
check "unlink/rmdir"                 [ ! -e "$SRC/newdir" ]
check "listing matches"              [ "$(ls -A "$MNT" | sort)" = "$(ls -A "$SRC" | sort)" ]
check "stat size matches"            [ "$(stat -c %s "$MNT/big.bin")" = "$(stat -c %s "$SRC/big.bin")" ]
cp "$SRC/a.bin" "$SRC/a2.bin"; cat "$MNT/a2.bin" >/dev/null
A2=$(inohex "$SRC/a2.bin")
rm "$MNT/a2.bin"
check "deleting a file drops its copy" [ ! -f "$CACHE/data/$A2" ]

say "mmap read"
check "mmap content matches"         python3 -I -c '
import mmap, sys, hashlib
with open(sys.argv[1], "rb") as f, mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
    h = hashlib.sha256(m).hexdigest()
sys.exit(h != hashlib.sha256(open(sys.argv[2], "rb").read()).hexdigest())
' "$MNT/b.bin" "$SRC/b.bin"

say "killing the daemon mid-copy leaves no partial file"
D=$(inohex "$SRC/d.bin")
stop; start --test-copy-delay-ms 1500
( cat "$MNT/d.bin" >/dev/null 2>&1 ) &
sleep 1
kill -9 "$PID"; wait "$PID" 2>/dev/null; PID=
fusermount3 -uz "$MNT"
check "no d entry in cache"          [ ! -e "$CACHE/data/$D" ]
start
check "restart is clean"             not grep -q 'dropped' "$LOG"
check "d content matches"            same "$SRC/d.bin" "$MNT/d.bin"
stop

say "cache directory safety"
check "marker file created"          [ -f "$CACHE/.ssdcachefs" ]
mkdir -p "$W/foreign/data"
echo keep >"$W/foreign/data/notes.txt"; echo keep >"$W/foreign/data/1a2b"
check "refuses non-empty unmarked dir" refuses --cache-dir "$W/foreign" --cache-max-size 1M
check "error says why"               grep -q 'not created by ssdcachefs' "$W/err"
check "foreign files untouched"      [ -f "$W/foreign/data/notes.txt" ] && [ -f "$W/foreign/data/1a2b" ]
check "refuses cache inside source"  refuses --cache-dir "$SRC/cache" --cache-max-size 1M
check "nothing created in source"    [ ! -e "$SRC/cache" ]
check "refuses source inside cache"  refuses --cache-dir "$W" --cache-max-size 1M
check "refuses cache inside mountpoint" refuses --cache-dir "$MNT/cache" --cache-max-size 1M
mkdir -p "$W/empty/data"
start --cache-dir "$W/empty"         # later --cache-dir wins
check "accepts an empty unmarked dir" [ -f "$W/empty/.ssdcachefs" ]
stop
echo keep >"$CACHE/data/README"
start
check "unexpected file in our cache kept" [ -f "$CACHE/data/README" ]
check "unexpected file logged"       grep -q 'ignoring unexpected entry .*README' "$LOG"
stop
rm "$CACHE/data/README"

echo
echo "passed: $PASS  failed: $FAIL   (log: $LOG)"
[ "$FAIL" = 0 ]
