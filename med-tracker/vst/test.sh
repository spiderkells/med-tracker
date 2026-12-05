#!/usr/bin/env bash
# Offline tests: the toolchain's VST2 host test, then the tracker's own functional test.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${MPC_VST:?set MPC_VST to a checkout of github.com/open-mpc/mpc-vst-plugins}"
"$MPC_VST/tools/test_port.sh" vst/vst.json
mkdir -p build && rm -rf build/testdata && cp -r data build/testdata
g++ -std=gnu++11 -g -O1 -fsanitize=address,undefined -Isrc -I"$MPC_VST/wrapper" \
    src/med_engine.cpp src/mpc_port.cpp test/med_test.cpp -lpthread -o build/med_test
./build/med_test build/testdata
