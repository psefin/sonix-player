#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
temp=$(mktemp -d)
trap 'rm -rf "$temp"' EXIT
cc -O2 -Wall -I. tools/webdav/test.c src/system/streaming/webdav.c src/system/streaming/webdav_client.c src/system/streaming/davmedia.c src/system/decode/growfile.c src/system/core/md5.c \
  src/system/ebook/epub_xml.c -lpthread -lsqlite3 -o "$temp/check"
"$temp/check" "$temp"
