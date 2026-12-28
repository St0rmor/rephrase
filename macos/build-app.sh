#!/bin/sh
set -eu

cd "$(dirname "$0")/.."
cargo build --offline --release --target-dir target
app="target/Rephrase.app"
mkdir -p "$app/Contents/MacOS"
cp macos/Info.plist "$app/Contents/Info.plist"
cp target/release/rephrase "$app/Contents/MacOS/rephrase"
codesign --force --sign - "$app"
printf 'Built %s/%s\n' "$PWD" "$app"
