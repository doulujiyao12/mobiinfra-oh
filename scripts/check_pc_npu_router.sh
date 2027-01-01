#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -f "$out/libmobi_pc_npu.so" "$out/router"; rmdir "$out"' EXIT
native=entry/src/main/cpp
flags=(-std=c++17 -I"$native" -I"$native/inference_sdk/include" tests/pc_npu/router.cpp -ldl)
"${CXX:-g++}" "${flags[@]}" -o "$out/router"
LD_LIBRARY_PATH="$out" "$out/router" absent
"${CXX:-g++}" "${flags[@]}" -DTEST_PLUGIN -shared -fPIC -o "$out/libmobi_pc_npu.so"
LD_LIBRARY_PATH="$out" "$out/router"
echo "PC-NPU router checks passed"
