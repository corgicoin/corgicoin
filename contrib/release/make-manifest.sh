#!/bin/bash
# Make SHA256SUMS for the files of a release, and (optionally) sign it.
#
#   contrib/release/make-manifest.sh <release-dir> [<gpg-key-id>]
#
# <release-dir> holds the files to publish (binaries, archives). SHA256SUMS lists them by bare name, in sorted order, so
# the same files always give the same manifest. With a gpg key id the manifest is signed (SHA256SUMS.asc, detached, ASCII).
# Sign on a machine that is not the build machine, and publish the key's fingerprint somewhere other than the release page.
#
# With RELEASE_VERSION set, the manifest starts with the release it is for and its date (RELEASE_DATE, default today in UTC),
# as comment lines that sha256sum skips. The signature covers them, so an old signed release cannot pass for a new one.
set -eu
DIR=${1:?usage: make-manifest.sh <release-dir> [<gpg-key-id>]}
KEY=${2:-}
cd "$DIR"
rm -f SHA256SUMS SHA256SUMS.asc
# the files, in byte order, one argument each: a name with a space in it stays one name. A name with a newline or a
# backslash in it cannot be written in a manifest that tools read back line by line, so it is refused.
export LC_ALL=C
set --
for f in *; do
    [ -f "$f" ] || continue
    case $f in
        *\\*|*'
'*) echo "refusing a file name with a backslash or a newline in it: $f" >&2; exit 1 ;;
    esac
    set -- "$@" "$f"
done
[ $# -gt 0 ] || { echo "no files in $DIR" >&2; exit 1; }
VERSION=${RELEASE_VERSION:-}
case $VERSION in *[!A-Za-z0-9._-]*) echo "RELEASE_VERSION may hold letters, digits, dot, dash and underscore only" >&2; exit 1 ;; esac
{
    if [ -n "$VERSION" ]; then
        echo "# release: $VERSION"
        echo "# date: ${RELEASE_DATE:-$(date -u +%Y-%m-%d)}"
    fi
    sha256sum -- "$@"
} > SHA256SUMS
echo "wrote $# entries to $DIR/SHA256SUMS"
if [ -n "$KEY" ]; then
    gpg --batch --yes --local-user "$KEY" --armor --detach-sign --output SHA256SUMS.asc SHA256SUMS
    echo "signed: $DIR/SHA256SUMS.asc"
fi
