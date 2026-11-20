#!/bin/zsh
# Build + ad-hoc sign the EL1 Phase 0A micro-spike. The hypervisor entitlement is mandatory:
# an unsigned (or unentitled) binary gets HV_DENIED from hv_vm_create.
set -e
cd "$(dirname "$0")"
clang++ -std=c++17 -O2 -Wall el1_spike.cpp -o el1-spike -framework Hypervisor
codesign --force --sign - --entitlements el1-spike.entitlements el1-spike
echo "built + signed: $(pwd)/el1-spike"
