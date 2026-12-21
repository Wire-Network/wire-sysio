#!/bin/sh
# S3 gate: RPM payload, scriptlets, version tag, and containerized install.
# Usage: verify-rpm.sh <rpm>
set -e
r="$1"
[ -f "$r" ] || { echo "S3 FAIL: rpm not found: $r"; exit 1; }
fail() { echo "S3 FAIL: $1"; exit 1; }
l=$(rpm -qlp "$r" 2>/dev/null)
# The wire-sysio programs install DIRECTLY at /usr/bin under their own names --
# no private home, no symlink indirection. (wire-cdt's /usr/lib/cdt home exists
# solely because it bundles clang/lld/llvm-* binaries whose names collide with
# the distro's toolchain packages; wire-sysio bundles no such thing.)
for f in /usr/bin/nodeop /usr/bin/clio /usr/bin/kiod /usr/lib/systemd/system/wire-sysio-nodeop.service /usr/lib/tmpfiles.d/wire-sysio.conf /etc/logrotate.d/wire-sysio-nodeop; do
    echo "$l" | grep -qx "$f" || fail "payload missing $f"
done
echo "$l" | grep -q "^/usr/include/" && fail "base rpm leaks headers"
rpm -qp --scripts "$r" 2>/dev/null | grep -q "enable --now wire-sysio-nodeop" || fail "%post missing enable --now"
v=$(rpm -qp --qf '%{VERSION}' "$r" 2>/dev/null)
case "$v" in *-*) fail "version tag contains hyphen: $v" ;; esac
pkgdir=$(cd "$(dirname "$r")" && pwd)
docker run --rm -v "$pkgdir":/pkg fedora:latest bash -ec "
    dnf install -y /pkg/$(basename "$r") >/dev/null
    rpm -q wire-sysio
    test -x /usr/bin/nodeop
    test -f /etc/logrotate.d/wire-sysio-nodeop
" || fail "fedora container install"
# S6: runtime verification -- the installed service must enable, start, and
# stay up inside a systemd-enabled container.
"$(cd "$(dirname "$0")" && pwd)/verify-service-start.sh" rpm "$r" || fail "S6 service-start stage"
echo "S3 PASS: $r"
