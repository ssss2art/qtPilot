#!/usr/bin/env bash
# Build and run test_compat_expected with the local GCC against QT_DIR, without
# the full test tree (which fetches googletest). On GCC 10/11/12 this exercises
# the probe's own expected implementation in the configuration that uses it.
#
#   QT_DIR=/path/to/qt/5.15.1/release_shared scripts/test-compat-expected-gcc.sh [work-dir]
set -euo pipefail

src_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work_dir="${1:-${src_dir}/build/compat-expected-gcc}"
: "${QT_DIR:?set QT_DIR to a Qt 5.15 install}"

mkdir -p "${work_dir}"
cd "${work_dir}"

std=c++23
if ! echo 'int main(){}' | g++ -std=c++23 -x c++ - -o /dev/null 2>/dev/null; then
    std=c++20
fi
echo "g++ $(g++ -dumpfullversion) -std=${std}"

"${QT_DIR}/bin/moc" "${src_dir}/tests/test_compat_expected.cpp" -o test_compat_expected.moc
g++ -std="${std}" -Wall -Wextra -Werror -fPIC \
    -I. -I"${src_dir}/src/probe" \
    -I"${QT_DIR}/include" -I"${QT_DIR}/include/QtCore" -I"${QT_DIR}/include/QtTest" \
    "${src_dir}/tests/test_compat_expected.cpp" -o test_compat_expected \
    -L"${QT_DIR}/lib" -lQt5Test -lQt5Core -Wl,-rpath,"${QT_DIR}/lib"

QT_QPA_PLATFORM=minimal ./test_compat_expected
