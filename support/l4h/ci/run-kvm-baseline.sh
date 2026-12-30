#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Run the real KVM x86_64 release l4h Linux PV probe and vmbench baseline.
# Preserves raw QEMU serial logs and validates a per-run nonce so stale
# artifacts can never masquerade as fresh execution evidence.
#
# Usage: run-kvm-baseline.sh <l4h-dir> <results-dir>
set -euo pipefail

if [ "$#" -ne 2 ]; then
	echo "usage: $0 <l4h-dir> <results-dir>" >&2
	exit 2
fi

l4h_dir=$(realpath "$1")
results_dir=$2
script_dir=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=support/l4h/ci/l4h-pin.env
source "$script_dir/l4h-pin.env"

mkdir -p "$results_dir"
results_dir=$(realpath "$results_dir")

export L4H_PREBUILT=1
export L4H_RELEASE=1
export L4H_QEMU_CPU=${L4H_QEMU_CPU:-"host,-vmx,-svm,+invtsc"}

l4h_repo=${L4H_REPO:-$L4H_DEFAULT_REPO}
l4h_sha=${L4H_SHA:-$L4H_DEFAULT_SHA}
vmbench_iters=${VMBENCH_ITERS:-5}
run_nonce=${L4H_PV_NONCE:-"${GITHUB_RUN_ID:-local}-${GITHUB_RUN_ATTEMPT:-0}-$(date -u +%s)-$$"}

echo "=== Step 1: KVM & runner environment probe ==="
if [ ! -c /dev/kvm ] || [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
	echo "FATAL: /dev/kvm is not an accessible character device" >&2
	ls -la /dev/kvm 2>&1 || true
	exit 1
fi

cpu_model=$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | xargs || echo unknown)
cpu_count=$(grep -c '^processor' /proc/cpuinfo || echo 0)
mem_total=$(awk '/^MemTotal:/ { printf "%.1f GiB", $2/1048576 }' /proc/meminfo || echo unknown)
qemu_ver=$(qemu-system-x86_64 --version | head -n1)
kvm_intel_nested=$(cat /sys/module/kvm_intel/parameters/nested 2>/dev/null || echo absent)
kvm_amd_nested=$(cat /sys/module/kvm_amd/parameters/nested 2>/dev/null || echo absent)

{
	echo "timestamp_utc=$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
	echo "run_nonce=$run_nonce"
	echo "l4h_repo=$l4h_repo"
	echo "l4h_sha=$l4h_sha"
	echo "l4h_release=1"
	echo "l4h_qemu_cpu=$L4H_QEMU_CPU"
	echo "dev_kvm=$(ls -l /dev/kvm)"
	echo "cpu_model=$cpu_model"
	echo "cpu_count=$cpu_count"
	echo "mem_total=$mem_total"
	echo "qemu_version=$qemu_ver"
	echo "kvm_intel_nested=$kvm_intel_nested"
	echo "kvm_amd_nested=$kvm_amd_nested"
	echo "l4h_cache_hit=${L4H_CACHE_HIT:-unknown}"
} | tee "$results_dir/kvm-probe.txt"

cp "$l4h_dir/MANIFEST.txt" "$results_dir/MANIFEST.txt"

echo "=== Step 2: Boot release seL4 + l4h-host + Linux PV dom0 + child PV guest ==="
out=$l4h_dir/build/guest
mkdir -p "$out"
"$l4h_dir/tools/mkinitramfs.sh" "$out/vm.cpio.gz" "$l4h_dir/tests/guest/init-vm" >/dev/null
"$l4h_dir/tools/mkinitramfs.sh" "$out/linux-probe.cpio.gz" \
	"$script_dir/init-linux-probe" \
	"$l4h_dir/tools/l4hctl/target/release/l4hctl" \
	"$out/vm.cpio.gz" >/dev/null

L4H_MEM=${L4H_MEM:-2G} L4H_DOM0_MEM_MB=256 L4H_DOM0_VCPUS=1 \
	L4H_TEST_FAIL_PATTERN='L4H_PV_PROBE: FAIL:' \
	"$l4h_dir/tools/run-dom0.sh" \
	"$out/linux-probe.cpio.gz" \
	"console=hvc0 L4H_PV_NONCE=$run_nonce" \
	180 | tee "$results_dir/probe-console.log"

cp "$l4h_dir/build/qemu.log" "$results_dir/qemu-probe.log"

expected_pass="L4H_PV_PROBE: PASS nonce=$run_nonce inner_virt=none"
if ! grep -aq "$expected_pass" "$results_dir/qemu-probe.log"; then
	echo "FATAL: missing expected probe pass line: $expected_pass" >&2
	tail -n 120 "$results_dir/qemu-probe.log" >&2 || true
	exit 1
fi
if grep -aq "L4H_PV_PROBE: FAIL:" "$results_dir/qemu-probe.log"; then
	echo "FATAL: probe reported failure" >&2
	exit 1
fi

echo "=== Step 3: Linux PV vmbench baseline (iterations=$vmbench_iters) ==="
"$l4h_dir/tests/run-vmbench.sh" "$vmbench_iters" | tee "$results_dir/vmbench.txt"
cp "$l4h_dir/build/qemu.log" "$results_dir/qemu-vmbench.log"

if ! grep -aq "VMBENCH: done" "$results_dir/qemu-vmbench.log"; then
	echo "FATAL: VMBENCH did not finish cleanly" >&2
	tail -n 120 "$results_dir/qemu-vmbench.log" >&2 || true
	exit 1
fi

echo "=== Step 4: Write summary ==="
{
	echo "## l4h x86_64 Release Linux PV Baseline (KVM)"
	echo ""
	echo "- **l4h**: \`$l4h_repo@$l4h_sha\` (\`L4H_RELEASE=1\`)"
	echo "- **Run nonce**: \`$run_nonce\`"
	echo "- **Cache hit**: \`${L4H_CACHE_HIT:-unknown}\`"
	echo "- **Runner CPU**: $cpu_model ($cpu_count vCPUs, $mem_total)"
	echo "- **QEMU**: $qemu_ver (\`-enable-kvm -cpu $L4H_QEMU_CPU\`)"
	echo "- **Probe**: \`$(grep -a "$expected_pass" "$results_dir/qemu-probe.log" | tail -n1)\`"
	echo ""
	echo "### Linux PV Memory Overhead & Lifecycle Latency (\`VMB_N=$vmbench_iters\`)"
	echo '```'
	sed 's/^VMBENCH: //' "$results_dir/vmbench.txt"
	echo '```'
	echo ""
	echo "### Release Stack Manifest"
	echo '```'
	cat "$results_dir/MANIFEST.txt"
	echo '```'
} > "$results_dir/summary.md"

cat "$results_dir/summary.md"
if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
	cat "$results_dir/summary.md" >> "$GITHUB_STEP_SUMMARY"
fi
