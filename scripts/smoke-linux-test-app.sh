#!/usr/bin/env bash
# Run the repo's own test app under the Linux launcher with the probe injected,
# headless, so a controller on another host can connect and drive it.
#
#   QT_DIR=/path/to/qt/5.15.1/release_shared scripts/smoke-linux-test-app.sh <build-dir> [port]
set -euo pipefail

build_dir="${1:?build dir}"
port="${2:-9240}"
: "${QT_DIR:?set QT_DIR to the Qt 5.15 install the build used}"

export LD_LIBRARY_PATH="${QT_DIR}/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
export QT_PLUGIN_PATH="${QT_DIR}/plugins"
export QT_QPA_PLATFORM=offscreen
export QT_QUICK_BACKEND=software

exec "${build_dir}/bin/qtPilot-launcher" \
    --probe "${build_dir}/lib/libqtPilot-probe-qt5.15.so" \
    --port "${port}" \
    "${build_dir}/bin/qtPilot-test-app"
