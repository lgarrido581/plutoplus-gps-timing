#!/bin/sh
# Select LibreSDR PPS input at runtime (pps_counter CTRL[2]).
#   set_pps_source.sh mmcx|cn1|status
# CTRL @ 0x7C460004: bit0=enable, bit2=pps_src (0=pps_in/CN1, 1=pps_in_alt/MMCX)
set -eu
CTRL=0x7C460004
SRC_FILE=/etc/gps-pps-source

usage() {
    echo "usage: $0 mmcx|cn1|status" >&2
    exit 1
}

[ $# -ge 1 ] || usage
cmd=$1

rd() { devmem "$CTRL" 32; }

case "$cmd" in
    status)
        v=$(rd)
        n=$(printf '%d' "$v")
        if [ $((n & 4)) -ne 0 ]; then src=mmcx; else src=cn1; fi
        echo "CTRL=$v  pps_src=$src  (bit2=$([ $((n & 4)) -ne 0 ] && echo 1 || echo 0))"
        ;;
    mmcx|cn1)
        cur=$(rd)
        n=$(printf '%d' "$cur")
        n=$(( n | 1 ))
        if [ "$cmd" = mmcx ]; then
            n=$(( n | 4 ))
        else
            n=$(( n & ~4 ))
        fi
        devmem "$CTRL" 32 "$(printf '0x%X' "$n")"
        echo "$cmd" > "$SRC_FILE" 2>/dev/null || true
        exec "$0" status
        ;;
    *)
        usage
        ;;
esac
