#!/usr/bin/env bash
# Build the qtPilot probe, launcher and test app for Debian 11 (bullseye) amd64.
#
# Run inside a bullseye chroot (GCC 10). QT_DIR must point at a Qt 5.15 install
# built for bullseye; the build is a Release build because the target's Qt is
# a release build.
#
#   QT_DIR=/path/to/qt/5.15.1/release_shared scripts/build-linux-bullseye.sh [build-dir]
set -euo pipefail

src_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="${1:-${src_dir}/build/linux-bullseye-amd64}"
: "${QT_DIR:?set QT_DIR to the bullseye Qt 5.15 install}"

cmake -S "${src_dir}" -B "${build_dir}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DQTPILOT_QT_DIR="${QT_DIR}" \
    -DQTPILOT_BUILD_TESTS=OFF \
    -DQTPILOT_BUILD_TEST_APP=ON \
    -DQTPILOT_ENABLE_QML=ON

cmake --build "${build_dir}" --parallel "$(nproc)"
