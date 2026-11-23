#!/bin/sh
set -eu
cd -- "$(dirname -- "$0")/.."
work=$(mktemp -d "${TMPDIR:-/tmp}/ergomotion-tests.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
for source in tests/*_test.cpp; do
  "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -Ifirmware "$source" -o "$work/test"
  "$work/test"
done
python3 -B -m unittest discover -s tests
