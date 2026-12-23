#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Einmalig: openfpgaOS-SDK in der festgelegten Fassung holen und das Docker-Image mit dem Compiler bauen.
set -euo pipefail
cd "$(dirname "$0")"; . ./umgebung.sh
if [ ! -d "$OPENFPGA_SDK" ]; then
  mkdir -p "$OPENFPGA_SDK"; git -C "$OPENFPGA_SDK" init -q
  git -C "$OPENFPGA_SDK" fetch -q --depth 1 https://github.com/openfpgaOS/openfpgaSDK.git "$SDK_COMMIT"
  git -C "$OPENFPGA_SDK" -c advice.detachedHead=false checkout -q FETCH_HEAD
fi
"${DOCKER[@]}" build -t "$IMAGE" - < Dockerfile
echo "SDK: $OPENFPGA_SDK"
