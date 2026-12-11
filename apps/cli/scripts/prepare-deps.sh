#!/bin/sh
set -eu
cd "$(dirname "$0")/../../.."
# Existing checkouts keep the old MiniRTC URL until it is synced from .gitmodules.
git submodule sync --recursive
git submodule update --init --recursive
