#!/usr/bin/env bash
#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (C) 2026 Intel Corporation. All rights reserved.

testdir=$(readlink -f "$(dirname "$0")")
rootdir=$(readlink -f "$testdir/../../..")
source "$rootdir/test/common/autotest_common.sh"
source "$rootdir/test/nvmf/common.sh"

rpc_py="$rootdir/scripts/rpc.py"

# Hard requirements for this test's parsing/data-integrity check.
if ! hash jq nvme 2>/dev/null; then
	echo "iosplit test requires jq and nvme-cli"
	exit 1
fi

# Splitting config: small chunk + threshold so a modest IO splits into several sub-IOs.
CHUNK_SIZE=16384
SPLIT_THRESHOLD=32768
# Data-integrity payload (256 KiB) is well above SPLIT_THRESHOLD, so it must split.
DI_BYTES=$((256 * 1024))

SUB_NQN="nqn.2016-06.io.spdk:cnode1"
SUB_SERIAL="SPDKIOSPLIT0000001"

nvme_dev=""

cleanup() {
	# Best-effort teardown; safe to call even if steps above failed.
	if [ -n "$nvme_dev" ]; then
		$NVME_DISCONNECT -n "$SUB_NQN" 2>/dev/null || :
		waitforserial_disconnect "$SUB_SERIAL" 2>/dev/null || :
	fi
	nvmftestfini || :
	rm -f /tmp/iosplit_in /tmp/iosplit_out
}

# NVME_CONNECT/NVME_DISCONNECT default to the plain commands but may be overridden by the harness.
NVME_DISCONNECT=${NVME_DISCONNECT:-"nvme disconnect"}

# Map a connected controller serial number to its /dev/nvmeXnY namespace device. Uses
# id-ctrl (stable across nvme-cli versions) rather than the volatile `nvme list -o json` schema.
get_dev_for_serial() {
	local serial=$1 dev
	for dev in $(get_nvme_devs); do
		if nvme id-ctrl "$dev" 2>/dev/null | grep -qE "^sn[[:space:]]*:[[:space:]]*${serial}([[:space:]]|$)"; then
			echo "$dev"
			return 0
		fi
	done
	return 1
}

nvmftestinit
nvmfappstart -m 0x2
trap cleanup EXIT

$rpc_py nvmf_create_transport $NVMF_TRANSPORT_OPTS

# Backing store: a single malloc bdev exercised end-to-end for data integrity.
$rpc_py bdev_malloc_create -b Malloc0 64 512

$rpc_py nvmf_create_subsystem "$SUB_NQN" -a -s "$SUB_SERIAL"
$rpc_py nvmf_subsystem_add_ns "$SUB_NQN" Malloc0
$rpc_py nvmf_subsystem_add_listener "$SUB_NQN" -t $TEST_TRANSPORT -a $NVMF_FIRST_TARGET_IP -s $NVMF_PORT

# Enable splitting with a small chunk so a >threshold IO fans out into several sub-IOs.
$rpc_py nvmf_iosplit_set_config --enable --chunk-size $CHUNK_SIZE --split-threshold $SPLIT_THRESHOLD
config=$($rpc_py nvmf_iosplit_get_config)
echo "iosplit config: $config"
[ "$(echo "$config" | jq '.enable // false')" = "true" ] || { echo "FAIL: iosplit not enabled"; exit 1; }

$NVME_CONNECT -t $TEST_TRANSPORT -n "$SUB_NQN" -a $NVMF_FIRST_TARGET_IP -s $NVMF_PORT
waitforserial "$SUB_SERIAL"

nvme_dev=$(get_dev_for_serial "$SUB_SERIAL") || { echo "FAIL: could not resolve iosplit device"; exit 1; }
echo "Resolved device=$nvme_dev"

# --- Data integrity: write a >threshold pattern and read it back byte-for-byte ---
# This exercises both the write-direction (RDMA-read then bdev-write) and read-direction
# (bdev-read then RDMA-write) split paths end-to-end through the target.
dd if=/dev/urandom of=/tmp/iosplit_in bs=1024 count=$((DI_BYTES / 1024))
dd if=/tmp/iosplit_in of="$nvme_dev" bs=1024 count=$((DI_BYTES / 1024)) oflag=direct
dd if="$nvme_dev" of=/tmp/iosplit_out bs=1024 count=$((DI_BYTES / 1024)) iflag=direct
cmp /tmp/iosplit_in /tmp/iosplit_out || { echo "FAIL: data integrity mismatch (split path corrupted data)"; exit 1; }
echo "Data integrity: PASS"

# --- Split stats: at least one command split, and sub-IOs >= split commands ---
stats=$($rpc_py nvmf_iosplit_get_stats)
echo "iosplit stats (after >threshold IO): $stats"
split_count=$(echo "$stats" | jq '.commands_split // 0')
sub_count=$(echo "$stats" | jq '.sub_ios_issued // 0')
[ "$split_count" -ge 1 ] || { echo "FAIL: commands_split=$split_count, expected >= 1"; exit 1; }
[ "$sub_count" -ge "$split_count" ] || { echo "FAIL: sub_ios_issued=$sub_count < commands_split=$split_count"; exit 1; }
echo "Split stats: PASS (commands_split=$split_count sub_ios_issued=$sub_count)"

# --- Fallback: a sub-threshold IO must NOT be split (commands_split unchanged) ---
before=$split_count
dd if=/dev/zero of="$nvme_dev" bs=512 count=1 oflag=direct
stats2=$($rpc_py nvmf_iosplit_get_stats)
echo "iosplit stats (after sub-threshold IO): $stats2"
after=$(echo "$stats2" | jq '.commands_split // 0')
[ "$after" -eq "$before" ] || { echo "FAIL: small IO was split (commands_split $before -> $after)"; exit 1; }
echo "Sub-threshold fallback: PASS (commands_split unchanged at $after)"

# Cleanup: disconnect, delete subsystem, remove temp files, clear trap, teardown.
$NVME_DISCONNECT -n "$SUB_NQN"
waitforserial_disconnect "$SUB_SERIAL"
nvme_dev=""
$rpc_py nvmf_delete_subsystem "$SUB_NQN"
rm -f /tmp/iosplit_in /tmp/iosplit_out
trap - SIGINT SIGTERM EXIT
nvmftestfini

echo "iosplit RDMA integration: PASS"
