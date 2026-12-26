#!/usr/bin/env bash
set -eu

if [ "$(id -u)" -ne 0 ]; then
    echo "The openspec feature must run as root." >&2
    exit 1
fi

VERSION="${VERSION:?OpenSpec version required}"

TAG="v${VERSION}"
ARCHIVE="/tmp/openspec-x64.tar.gz"
BINARY="/tmp/openspec"
trap 'rm -f "$ARCHIVE" "$BINARY"' EXIT

curl -fsSL "https://github.com/Fission-AI/OpenSpec/releases/download/${TAG}/openspec-linux-x64.tar.gz" -o "$ARCHIVE"

tar -xzf "$ARCHIVE" -C /tmp openspec
install -m 0755 "$BINARY" /usr/local/bin/openspec

/usr/local/bin/openspec --version