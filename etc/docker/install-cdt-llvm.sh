#!/bin/sh
set -eu

. /etc/os-release
suite="llvm-toolchain-${VERSION_CODENAME:?Ubuntu codename is required}-23"
curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key -o /usr/share/keyrings/apt-llvm.asc
printf 'deb [signed-by=/usr/share/keyrings/apt-llvm.asc] https://apt.llvm.org/%s/ %s main\n' \
  "$VERSION_CODENAME" "$suite" > /etc/apt/sources.list.d/apt-llvm.list
apt-get update

if [ "${1:-}" = --host-compiler ]; then
  apt-get install -y --no-install-recommends -t "$suite" clang-23 llvm-23
else
  apt-get install -y -t "$suite" \
    clang-23 llvm-23-dev libclang-23-dev libclang-rt-23-dev lld-23 patchelf
fi
