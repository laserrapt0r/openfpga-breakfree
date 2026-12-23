# SPDX-License-Identifier: GPL-3.0-or-later
# Gemeinsame Einstellungen, wird von den anderen Skripten eingelesen.
SDK_COMMIT=91864a6c360793c27c5db0ae0b50fba5e9f016e7      # openfpgaOS SDK 0.9.7
CACHE="${XDG_CACHE_HOME:-$HOME/.cache}/openfpga-breakfree"
export OPENFPGA_SDK="${OPENFPGA_SDK:-$CACHE/openfpgaSDK}"
IMAGE=breakfree-build
if docker info >/dev/null 2>&1; then DOCKER=(docker); else DOCKER=(sudo docker); fi
