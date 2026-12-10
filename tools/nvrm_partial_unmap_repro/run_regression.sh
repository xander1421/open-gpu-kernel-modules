#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${DIR}/../.." && pwd)"
EXPECT_BUG=0
if [[ "${1:-}" == "--expect-bug" ]]; then
    EXPECT_BUG=1
fi

gcc -O2 -Wall -Wextra "${DIR}/repro_vk_sparse.c" -o "${DIR}/repro_vk_sparse" -lvulkan
gcc -O2 -Wall -Wextra \
    -I"${ROOT}/src/common/sdk/nvidia/inc" \
    -I"${ROOT}/kernel-open/common/inc" \
    -I"${ROOT}/src/nvidia/arch/nvalloc/unix/include" \
    "${DIR}/repro_nvrm_partial_unmap.c" -o "${DIR}/repro_nvrm_partial_unmap"

run_checked_control() {
    local name="$1"
    shift
    local t0 out klog
    t0="$(date -Iseconds)"
    out="$("$@")"
    sleep 0.5
    klog="$(journalctl -k --since "$t0" --no-pager || true)"
    echo "=== control: ${name} ==="
    echo "$out"
    if echo "$klog" | grep -qE "intermapRegisterDmaMapping|gpu_vaspace\.c:(4155|1846)|nvAssert"; then
        echo "FAIL [${name}]: unexpected NVRM assertion in kernel log:"
        echo "$klog"
        return 1
    fi
    if echo "$out" | grep -qE "status=0x[1-9a-f]|VkResult -"; then
        echo "FAIL [${name}]: non-zero driver status"
        return 1
    fi
    echo "PASS [${name}]: 0 NVRM assertions, all statuses OK"
}

run_checked_control "vk_sparse_userspace" "${DIR}/repro_vk_sparse"
run_checked_control "rm_64k_phys_straddle" "${DIR}/repro_nvrm_partial_unmap" 9
run_checked_control "rm_2mib_aligned_partial_remap" "${DIR}/repro_nvrm_partial_unmap" 10

t0="$(date -Iseconds)"
out_trig="$("${DIR}/repro_nvrm_partial_unmap" 7)"
sleep 0.5
klog_trig="$(journalctl -k --since "$t0" -o short-precise --no-pager || true)"

echo "=== regression_target: rm_2mib_straddle_partial_unmap_remap ==="
echo "$out_trig"
echo "--- kernel log ---"
echo "$klog_trig"

hit_intermap=0
hit_vaspace=0
echo "$klog_trig" | grep -q "intermapRegisterDmaMapping: Failed to insert new mapping node" && hit_intermap=1 || true
echo "$klog_trig" | grep -q "gpu_vaspace\.c:4155" && echo "$klog_trig" | grep -q "gpu_vaspace\.c:1846" && hit_vaspace=1 || true

if [[ "$hit_intermap" -eq 1 && "$hit_vaspace" -eq 1 ]]; then
    echo "REPRODUCED: 2 MiB straddling partial unmap triggered intermapRegisterDmaMapping + gpu_vaspace.c:4155/1846"
    if [[ "$EXPECT_BUG" -eq 1 ]]; then
        exit 0
    fi
    exit 1
fi

if [[ "$EXPECT_BUG" -eq 1 ]]; then
    echo "UNREPRODUCED: expected bug signature did not appear"
    exit 1
fi

if ! echo "$out_trig" | grep -q "A) partial unmap .* -> status=0x1f"; then
    echo "FAIL: sub-page partial unmap did not return NV_ERR_INVALID_ARGUMENT (0x1f)"
    exit 1
fi
if echo "$klog_trig" | grep -qE "nvAssert"; then
    echo "FAIL: unexpected NVRM assertion after patched partial unmap"
    exit 1
fi

echo "PASS: sub-page partial unmap rejected with NV_ERR_INVALID_ARGUMENT (0x1f) cleanly"
exit 0
