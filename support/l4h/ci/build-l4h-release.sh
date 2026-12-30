#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Build the pinned x86_64 release l4h stack (seL4 + l4h-host + Linux PV + l4hctl)
# and pack a verifiable tarball for reuse across KVM jobs and CI runs.
#
# Usage: build-l4h-release.sh <l4h-dir> <out-tar.gz>
set -euo pipefail

if [ "$#" -ne 2 ]; then
	echo "usage: $0 <l4h-dir> <out-tar.gz>" >&2
	exit 2
fi

l4h_dir=$(realpath "$1")
out_archive=$2
script_dir=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=support/l4h/ci/l4h-pin.env
source "$script_dir/l4h-pin.env"

expected_repo=${L4H_REPO:-$L4H_DEFAULT_REPO}
expected_sha=${L4H_SHA:-$L4H_DEFAULT_SHA}

actual_sha=$(git -C "$l4h_dir" rev-parse HEAD)
if [ "$actual_sha" != "$expected_sha" ]; then
	echo "l4h HEAD mismatch: expected $expected_sha, got $actual_sha" >&2
	exit 1
fi

export L4H_RELEASE=1
export L4H_LINUX_CC=${L4H_LINUX_CC:-"ccache gcc"}

echo "=== Building release seL4 kernel ($actual_sha) ==="
"$l4h_dir/tools/build-kernel.sh"

echo "=== Building x86_64 Linux PV guest kernel ==="
"$l4h_dir/tools/build-linux.sh" vmlinux
if command -v ccache >/dev/null 2>&1; then
	ccache -s || true
fi
objcopy --strip-debug \
	"$l4h_dir/build/linux-l4h/vmlinux" \
	"$l4h_dir/build/linux-l4h/vmlinux.stripped"

echo "=== Building release l4hctl ==="
"$l4h_dir/tools/build-l4hctl.sh"

echo "=== Building release l4h-host & l4h-root ==="
"$l4h_dir/tools/build-host.sh"

echo "=== Packing release stack into $out_archive ==="
mkdir -p "$(dirname "$out_archive")"
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

mkdir -p \
	"$stage/build/sel4/bin" \
	"$stage/build/linux-l4h" \
	"$stage/host/target/x86_64-sel4-roottask/release" \
	"$stage/tools/l4hctl/target/release"

cp "$l4h_dir/build/sel4/bin/kernel.elf" \
	"$stage/build/sel4/bin/kernel.elf"
cp "$l4h_dir/build/linux-l4h/vmlinux.stripped" \
	"$stage/build/linux-l4h/vmlinux"
cp "$l4h_dir/build/linux-l4h/vmlinux.stripped" \
	"$stage/build/linux-l4h/vmlinux.stripped"
touch -r "$stage/build/linux-l4h/vmlinux" \
	"$stage/build/linux-l4h/vmlinux.stripped"
cp "$l4h_dir/host/target/x86_64-sel4-roottask/release/l4h-root.elf" \
	"$stage/host/target/x86_64-sel4-roottask/release/l4h-root.elf"
cp "$l4h_dir/tools/l4hctl/target/release/l4hctl" \
	"$stage/tools/l4hctl/target/release/l4hctl"

built_utc=$(date -u '+%Y-%m-%dT%H:%M:%SZ')
{
	echo "cache_schema=$L4H_CACHE_SCHEMA"
	echo "l4h_repo=$expected_repo"
	echo "l4h_sha=$actual_sha"
	echo "l4h_release=1"
	echo "l4h_arch=x86_64"
	echo "linux_version=$L4H_LINUX_VERSION"
	echo "built_utc=$built_utc"
	(
		cd "$stage"
		sha256sum \
			build/sel4/bin/kernel.elf \
			build/linux-l4h/vmlinux \
			build/linux-l4h/vmlinux.stripped \
			host/target/x86_64-sel4-roottask/release/l4h-root.elf \
			tools/l4hctl/target/release/l4hctl
	)
} > "$stage/MANIFEST.txt"

cp "$stage/MANIFEST.txt" "$(dirname "$out_archive")/MANIFEST.txt"
tar -C "$stage" -czf "$out_archive" \
	MANIFEST.txt \
	build/sel4/bin/kernel.elf \
	build/linux-l4h/vmlinux \
	build/linux-l4h/vmlinux.stripped \
	host/target/x86_64-sel4-roottask/release/l4h-root.elf \
	tools/l4hctl/target/release/l4hctl

ls -lh "$out_archive"
cat "$stage/MANIFEST.txt"
