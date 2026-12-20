#!/usr/bin/env bash
# Build the GitHub release APK: the normal BOLT release product with the
# alternate launcher icons from /storage/emulated/0/Documents/Icons and short
# RoC/TFT launcher labels.  Output: build/android_app/wc3-github-release.apk.
#
# Usage:
#   tools/android/build_github_release.sh [--icons-dir <dir>] [--install]
#                                         [--launch] [--serial <adb-serial>]
#                                         [--offline] [--cmake-args "<args>"]
#
# This is a packaging overlay of the release product (same applicationId,
# native build, PGO/BOLT pipeline); it is not a third variant.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
exec "$root/tools/android/build_apk.sh" --variant release --github-release "$@"
