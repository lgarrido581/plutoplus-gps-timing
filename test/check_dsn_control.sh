#!/bin/sh
# Exercise the real control handlers and REP dispatch without RF hardware.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
export TMPDIR="$build"
cd "$root"

build_fixture() {
    name=$1
    shift
    "${CXX:-c++}" -std=c++11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
        -I. "test/$name.cpp" -Wl,--gc-sections "$@" -o "$build/$name"
}

build_fixture test_release
for case in matching missing_tx_status malformed_tx_status malformed_args dechirp tx_running \
    error_envelopes capability invalid_op wrong_receiver stale_generation malformed_arg_matrix \
    tx_status_matrix stream_status_matrix envelope_matrix radio_id_serial ping_shape ping_escape \
    radio_id_create radio_id_persist serial_invalid_matrix serial_valid_bounds radio_id_unavailable \
    radio_id_corrupt radio_id_special_files; do
    "$build/test_release" "$case"
done

build_fixture filesystem_tests -Wno-unused-function -Wl,--wrap=rename,--wrap=link,--wrap=open,--wrap=fsync,--wrap=write
for case in dangling_final_symlink publish_race_symlink publish_race_regular fixed_tmp_fifo \
    fixed_tmp_symlink fixed_tmp_regular fixed_tmp_directory exclusive_temp_collision \
    directory_fsync_error file_fsync_cleanup write_failure_cleanup publish_failure_cleanup \
    concurrent_creators regular_final_symlink; do
    "$build/filesystem_tests" "$case"
done

for fixture in integration_release integration_radio_id; do
    build_fixture "$fixture" -Wno-unused-function -Wl,--wrap=zmq_bind -lzmq
    "$build/$fixture"
done
