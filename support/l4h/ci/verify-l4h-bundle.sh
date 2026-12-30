#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Verify and optionally unpack a cached/prebuilt x86_64 release l4h bundle.
# Refuses any archive whose manifest does not match the exact requested repo,
# commit SHA, release flag, cache schema, and binary SHA-256 digests.
#
# Usage: verify-l4h-bundle.sh <archive.tar.gz> [unpack-l4h-dir]
set -euo pipefail

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
	echo "usage: $0 <archive.tar.gz> [unpack-l4h-dir]" >&2
	exit 2
fi

archive=$1
unpack_dir=${2:-}
script_dir=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=support/l4h/ci/l4h-pin.env
source "$script_dir/l4h-pin.env"

expected_repo=${L4H_REPO:-$L4H_DEFAULT_REPO}
expected_sha=${L4H_SHA:-$L4H_DEFAULT_SHA}

if [ ! -f "$archive" ]; then
	echo "missing l4h bundle archive: $archive" >&2
	exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

tar -C "$tmp" -xzf "$archive" MANIFEST.txt
manifest=$tmp/MANIFEST.txt

check_field() {
	local key=$1
	local want=$2
	local got
	got=$(awk -F= -v k="$key" '$1 == k { print substr($0, index($0, "=") + 1); exit }' "$manifest")
	if [ "$got" != "$want" ]; then
		echo "bundle manifest mismatch for $key: expected '$want', got '$got'" >&2
		exit 1
	fi
}

check_field cache_schema "$L4H_CACHE_SCHEMA"
check_field l4h_repo "$expected_repo"
check_field l4h_sha "$expected_sha"
check_field l4h_release "1"
check_field l4h_arch "x86_64"

if [ -n "$unpack_dir" ]; then
	mkdir -p "$unpack_dir"
	tar -C "$unpack_dir" -xzf "$archive"
	(
		cd "$unpack_dir"
		grep -E '^[0-9a-f]{64}  ' MANIFEST.txt | sha256sum -c -
	)
	touch -r "$unpack_dir/build/linux-l4h/vmlinux" \
		"$unpack_dir/build/linux-l4h/vmlinux.stripped"
	echo "Verified and unpacked l4h release bundle ($expected_repo@$expected_sha) into $unpack_dir"
else
	echo "Verified l4h release bundle manifest ($expected_repo@$expected_sha)"
fi
