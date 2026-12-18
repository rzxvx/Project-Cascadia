#!/bin/sh
# Physical PPN NAND dump, including page metadata and read statuses.
# Run on a read-only apple_ppn Linux boot: dump.sh [--plan] OUTPUT_DIR
# Complete segments are checked by size and SHA-256 before a rerun skips them.
set -eu

usage() { echo "usage: $0 [--plan] OUTPUT_DIR" >&2; exit 2; }
fail() { echo "dump: $*" >&2; exit 1; }
plan=0
if [ "${1:-}" = --plan ]; then plan=1; shift; fi
[ "$#" -eq 1 ] || usage
out=$1
geo_dir=${PPNDUMP_GEOMETRY_DIR:-/sys/module/ppn_dump/parameters}
segment_blocks=500
reserve_bytes=1073741824

read_uint() {
    [ -r "$geo_dir/$1" ] || fail "missing geometry field $geo_dir/$1; load ppn_dump first"
    value=$(cat "$geo_dir/$1") || fail "cannot read $1"
    case $value in ''|*[!0-9]*) fail "invalid $1: $value" ;; esac
    [ "$value" -gt 0 ] || fail "zero $1"
    printf '%s\n' "$value"
}
failed_pages() {
    od -An -tu1 -v "$1" |
        awk '{for (i=1; i<=NF; i++) if ($i == 238) bad++} END {print bad+0}'
}
available_bytes() {
    avail_kib=$(df -Pk "$out" | awk 'NR == 2 {print $4}')
    case "$avail_kib" in ''|*[!0-9]*) fail "could not check free space" ;; esac
    printf '%s\n' "$((avail_kib * 1024))"
}
caus=$(read_uint caus)
blocks=$(read_uint blocks)
pages=$(read_uint mlc_pages)
raw_page=$(read_uint raw_page_bytes)
[ "$caus" -le 4 ] && [ "$blocks" -le 8192 ] || fail "unexpected NAND geometry"
case "$raw_page" in 8224|16448) ;; *) fail "unsupported raw page size $raw_page" ;; esac
case "$pages" in 128|256) ;; *) fail "unsupported MLC page count $pages" ;; esac
[ "$((segment_blocks * pages * raw_page))" -le 2147483647 ] ||
    fail "a segment would exceed the 32-bit read limit"
total=$((2 * caus * blocks * pages * (raw_page + 1)))
geometry="caus=$caus blocks=$blocks pages=$pages raw_page_bytes=$raw_page segment_blocks=$segment_blocks"
printf 'dump: %s\n' "$geometry"
printf 'dump: %s segments per bank, %s banks\n' \
    "$(((blocks + segment_blocks - 1) / segment_blocks))" "$((2 * caus))"
printf 'dump: expected raw data and status: %s bytes\n' "$total"
[ "$plan" -eq 0 ] || exit 0

[ -c /dev/ppndump ] && [ -c /dev/ppndump_st ] || fail "ppndump devices are absent"
[ -r /sys/module/apple_ppn/parameters/allow_write ] || fail "apple_ppn write gate is unknown"
case "$(cat /sys/module/apple_ppn/parameters/allow_write)" in
    N|0) ;; *) fail "apple_ppn is not in read-only mode" ;;
esac
if grep -q '^/dev/ftl' /proc/mounts; then fail "an FTL volume is mounted"; fi
mkdir -p "$out"
[ -w "$out" ] || fail "output directory is not writable: $out"
if [ -e "$out/.ppndump-geometry" ]; then
    [ "$(cat "$out/.ppndump-geometry")" = "$geometry" ] || fail "output contains a different geometry"
else
    [ -z "$(ls -A "$out")" ] || fail "output is nonempty without a geometry marker"
    printf '%s\n' "$geometry" > "$out/.ppndump-geometry"
fi
mkdir "$out/.dump.lock" 2>/dev/null || fail "another dump or stale lock exists in $out"
trap 'rmdir "$out/.dump.lock"' EXIT

remaining=$total
read_errors=0
for bus in 0 1; do
    cau=0
    while [ "$cau" -lt "$caus" ]; do
        first=0
        while [ "$first" -lt "$blocks" ]; do
            count=$segment_blocks
            [ "$count" -le "$((blocks - first))" ] || count=$((blocks - first))
            base="bus$bus-cau$cau.b$first.bin"
            bytes=$((count * pages * raw_page))
            st_bytes=$((count * pages))
            if [ -e "$out/$base.sha256" ]; then
                [ "$(stat -c %s "$out/$base")" -eq "$bytes" ] || fail "$base has the wrong size"
                [ "$(stat -c %s "$out/$base.st")" -eq "$st_bytes" ] || fail "$base.st has the wrong size"
                (cd "$out" && sha256sum -c "$base.sha256" >/dev/null) || fail "$base checksum failed"
                read_errors=$((read_errors + $(failed_pages "$out/$base.st")))
                remaining=$((remaining - bytes - st_bytes))
            else
                [ ! -e "$out/$base" ] && [ ! -e "$out/$base.st" ] &&
                    [ ! -e "$out/$base.part" ] && [ ! -e "$out/$base.st.part" ] ||
                    fail "incomplete $base exists; inspect it before retrying"
            fi
            first=$((first + count))
        done
        cau=$((cau + 1))
    done
done
available=$(available_bytes)
[ "$available" -ge "$((remaining + reserve_bytes))" ] ||
    fail "need $remaining bytes plus $reserve_bytes reserve; only $available available"
printf 'dump: %s bytes remain; %s bytes available at destination\n' "$remaining" "$available"

for bus in 0 1; do
    cau=0
    while [ "$cau" -lt "$caus" ]; do
        first=0
        while [ "$first" -lt "$blocks" ]; do
            count=$segment_blocks
            [ "$count" -le "$((blocks - first))" ] || count=$((blocks - first))
            base="bus$bus-cau$cau.b$first.bin"
            bytes=$((count * pages * raw_page))
            st_bytes=$((count * pages))
            if [ -e "$out/$base.sha256" ]; then
                printf 'dump: verified %s; skipping\n' "$base"
            else
                available=$(available_bytes)
                [ "$available" -ge "$((bytes + st_bytes + reserve_bytes))" ] ||
                    fail "need $((bytes + st_bytes)) bytes for $base plus $reserve_bytes reserve; only $available available"
                printf 'dump: reading bus %s cau %s blocks %s..%s\n' \
                    "$bus" "$cau" "$first" "$((first + count - 1))"
                printf '%s %s %s %s' "$bus" "$cau" "$first" "$count" > /dev/ppndump
                cat /dev/ppndump > "$out/$base.part"
                cat /dev/ppndump_st > "$out/$base.st.part"
                [ "$(stat -c %s "$out/$base.part")" -eq "$bytes" ] || fail "$base read was short"
                [ "$(stat -c %s "$out/$base.st.part")" -eq "$st_bytes" ] || fail "$base status read was short"
                bad=$(failed_pages "$out/$base.st.part")
                read_errors=$((read_errors + bad))
                mv "$out/$base.part" "$out/$base"
                mv "$out/$base.st.part" "$out/$base.st"
                (cd "$out" && sha256sum "$base" "$base.st" > "$base.sha256.part" &&
                    mv "$base.sha256.part" "$base.sha256")
                printf 'dump: saved %s (%s unreadable pages)\n' "$base" "$bad" | tee -a "$out/dump.log"
            fi
            first=$((first + count))
        done
        cau=$((cau + 1))
    done
done
if [ "$read_errors" -gt 0 ]; then
    printf 'dump: acquisition complete with %s unreadable pages (status 0xee in .st files)\n' "$read_errors" |
        tee -a "$out/dump.log"
    exit 1
fi
printf 'dump: complete, all pages read and all segments checked\n' | tee -a "$out/dump.log"
