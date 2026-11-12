#!/bin/sh
# Copyright (c) 2026 Michele Dipace <michele.dipace@kaffeine.net>
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Aminet and AROS Archives pair of one AROS build:
#
#   scripts/package-aros.sh i386|x86_64|aarch64 <dir with NetTime> <out dir>
#
# LHA must be a real LhA encoder (Koji Arai's lha); lhasa only unpacks.
# REPO_URL is the public repository the readme points at.
set -eu

target=$1 bindir=$2 outdir=$3
top=$(cd "$(dirname "$0")/.." && pwd)
repo=${REPO_URL:-https://github.com/kaffeine1/aros-nettime}

case $target in
i386)
	name=nettime.i386-aros
	aros=nettime.i386-aros
	long='AROS i386 (the ABIv0 of AROS One)'
	requires="AROS One i386 (ABIv0) with a TCP/IP stack (AROSTCP)"
	other1="the AROS x86_64 build is comm/net/nettime.x86_64-aros.lha"
	other2="the AROS aarch64 build is comm/net/nettime.aarch64-aros.lha"
	elf="ELF 32-bit LSB relocatable, Intel 80386"
	limits=""
	;;
x86_64)
	name=nettime.x86_64-aros
	aros=nettime.x86_64-aros-v11
	long="AROS x86_64 (AROS One 64-bit, ABIv11)"
	requires="AROS One x86_64 (ABIv11) with a TCP/IP stack (AROSTCP)"
	other1="the AROS i386 build is comm/net/nettime.i386-aros.lha"
	other2="the AROS aarch64 build is comm/net/nettime.aarch64-aros.lha"
	elf="ELF 64-bit LSB relocatable, x86-64"
	limits=""
	;;
aarch64)
	name=nettime.aarch64-aros
	aros=nettime.aarch64-aros
	long="AROS aarch64 (the Raspberry Pi port of AROS)"
	requires="AROS for the Raspberry Pi (aarch64) with AROSTCP"
	other1="the AROS i386 build is comm/net/nettime.i386-aros.lha"
	other2="the AROS x86_64 build is comm/net/nettime.x86_64-aros.lha"
	elf="ELF 64-bit LSB relocatable, ARM aarch64"
	limits="- aarch64: on a Raspberry Pi without a clock chip, AROS keeps the
  battery clock in the file DEVS:battclock. SAVE rewrites that file every
  time, and the next boot starts from the saved time instead of 1978.
- aarch64: the AROS system for the Raspberry Pi has no LhA. Unpack the
  archive on another computer and copy NetTime to the SD card."
	;;
*)
	echo "unknown target: $target" >&2
	exit 1
	;;
esac

bin=$bindir/NetTime
[ -f "$bin" ] || { echo "missing $bin" >&2; exit 1; }
file "$bin" | grep -q "$elf.*AROS" ||
	{ echo "$bin is not an AROS $target binary" >&2; exit 1; }
version=$(strings "$bin" | sed -n 's/^\$VER: NetTime \([0-9.]*\) .*/\1/p')
[ -n "$version" ] || { echo "$bin has no version string" >&2; exit 1; }
tag=${SOURCE_TAG:-v$version}
short="Sets the clock from NTP with time zones"

mkdir -p "$outdir/aminet" "$outdir/arosarchives"
outdir=$(cd "$outdir" && pwd)
am=$outdir/aminet/$name
ar=$outdir/arosarchives/$aros
stage=$outdir/stage-$target
rm -rf "$stage" "$am.lha" "$am.readme" "$ar.lha" "${ar}_lha.readme"
mkdir -p "$stage/NetTime"

LIMITS=$limits awk -v tl="$long" -v rq="$requires" -v o1="$other1" \
    -v o2="$other2" -v tag="$tag" -v repo="$repo" '
	/^@ARCH_LIMITS@$/ { if (ENVIRON["LIMITS"] != "") print ENVIRON["LIMITS"]; next }
	{
		gsub(/@TARGET_LONG@/, tl); gsub(/@REQUIRES@/, rq)
		gsub(/@OTHER1@/, o1); gsub(/@OTHER2@/, o2)
		gsub(/@SOURCE_TAG@/, tag); gsub(/@REPO_URL@/, repo)
		print
	}' "$top/packaging/nettime.readme.in" > "$stage/body"

{
	printf 'Short:        %s\n' "$short"
	printf 'Author:       Michele Dipace\n'
	printf 'Uploader:     michele.dipace@kaffeine.net (Michele Dipace)\n'
	printf 'Type:         comm/net\n'
	printf 'Version:      %s\n' "$version"
	printf 'Requires:     %s\n' "$requires"
	printf 'Architecture: i386-aros\n\n'
	cat "$stage/body"
} > "$am.readme"

{
	printf 'name: NetTime\n'
	printf 'description: %s\n' "$short"
	printf 'version: %s\n' "$version"
	printf 'author: Michele Dipace\n'
	printf 'submitter: Michele Dipace\n'
	printf 'email: michele.dipace@kaffeine.net\n'
	printf 'url: %s\n' "$repo"
	printf 'category: network/misc\n'
	printf 'requirements: %s\n' "$requires"
	printf 'license: GPL\n'
	printf 'distribute: yes\n'
	printf 'hend:\n'
	cat "$stage/body"
} > "${ar}_lha.readme"

fail=0
[ ${#short} -le 40 ] || { echo "Short longer than 40" >&2; fail=1; }
for f in "$am.readme" "${ar}_lha.readme"; do
	if LC_ALL=C grep -q "$(printf '[\r\200-\377]')" "$f"; then
		echo "$f: CR or non-ASCII byte" >&2; fail=1
	fi
	awk 'length > 78 { print FILENAME ": line " NR " has " length " columns"; bad = 1 }
		END { exit bad }' "$f" >&2 || fail=1
done
for f in "$name.lha" "$name.readme"; do
	[ ${#f} -le 30 ] || { echo "$f: name longer than 30" >&2; fail=1; }
done
[ $fail -eq 0 ] || exit 1

cp "$bin" "$stage/NetTime/NetTime"
chmod 755 "$stage/NetTime/NetTime"
cp "$am.readme" "$stage/NetTime/NetTime.readme"
cp "$top/LICENSE" "$stage/NetTime/"

(cd "$stage" && COPYFILE_DISABLE=1 "${LHA:-lha}" aq --ignore-mac-files "$am.lha" NetTime)
cp "$am.lha" "$ar.lha"
rm -rf "$stage"
(cd "$outdir" && shasum -a 256 "aminet/$name.lha" "aminet/$name.readme" \
	"arosarchives/$aros.lha" "arosarchives/${aros}_lha.readme") >> "$outdir/SHA256SUMS"
echo "$am.lha"
echo "$ar.lha"
