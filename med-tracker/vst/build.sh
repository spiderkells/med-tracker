#!/usr/bin/env bash
# Builds the MPC plugin (Gen1 armv7 .so + skin) with the open-mpc toolchain. Needs Docker.
#   MPC_VST=/path/to/mpc-vst-plugins vst/build.sh
set -euo pipefail
cd "$(dirname "$0")/.."
: "${MPC_VST:?set MPC_VST to a checkout of github.com/open-mpc/mpc-vst-plugins}"
"$MPC_VST/tools/build_port.sh" vst/vst.json
# the data folder (songs, samples) is added next to the .so by the release step (release.py --extra data:data)
