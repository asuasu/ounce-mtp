#!/bin/sh
# SPDX-License-Identifier: MIT
# Create the files mtp-selftest uploads: edge-case sizes plus one large file
# for the speed measurement.
#   make-testfiles.sh DIR [LARGE_MIB]   (LARGE_MIB defaults to 1024)
set -e
dir=${1:?usage: make-testfiles.sh DIR [LARGE_MIB]}
large=${2:-1024}
mkdir -p "$dir"
cd "$dir"
: > empty.bin
head -c 777 /dev/urandom > odd777.bin
head -c 500 /dev/urandom > zlp500.bin       # 12 + 500 = one 512-byte packet
head -c 1012 /dev/urandom > zlp1012.bin     # 12 + 1012 = two 512-byte packets
head -c 1048564 /dev/urandom > chunkm12.bin # 12 + size = the 1 MiB chunk
head -c 2097152 /dev/urandom > two-mib.bin
head -c $((large * 1048576)) /dev/urandom > "big${large}m.bin"
ls -l
