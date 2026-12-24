#!/bin/sh
# Builds the PC helper (Windows, 64-bit) into pc-helper/release/. Needs Go (go.dev).
# FFmpeg, yt-dlp and the rest aren't shipped: the helper offers to download them on first start (src/tools.go).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
export CGO_ENABLED=0 GOOS=windows GOARCH=amd64
mkdir -p "$HERE/release"
cd "$HERE/src"
go build -trimpath -ldflags "-s -w -X main.appName=STREDS" -o "$HERE/release/STREDSHelper.exe" .
cp "$HERE/README.txt" "$HERE/release/README.txt"
echo "built: $HERE/release"
