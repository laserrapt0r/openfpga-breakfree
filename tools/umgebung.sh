# SPDX-License-Identifier: GPL-3.0-or-later
# Gemeinsame Einstellungen, wird von den anderen Skripten eingelesen.
SDK_COMMIT=792677f75d6bdf9cdc7f35967c3912399f9cb80f      # openfpgaOS SDK 1.0.0
CACHE="${XDG_CACHE_HOME:-$HOME/.cache}/openfpga-breakfree"
export OPENFPGA_SDK="${OPENFPGA_SDK:-$CACHE/openfpgaSDK-1.0.0}"
IMAGE=breakfree-build
if docker info >/dev/null 2>&1; then DOCKER=(docker); else DOCKER=(sudo docker); fi
