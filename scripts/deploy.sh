#!/bin/sh
# deploy.sh - copy the built x86_64 binaries and run script to the QNX VM.
# Run from the repo root in a shell where the QNX SDP environment is set
# (qnxsdp-env.bat / qnxsdp-env.sh) after `make`.
#
# Usage: sh scripts/deploy.sh <vm-ip> [user]
#
# TODO(Sai): confirm the VM's ssh user / target folder (open item in the
# Technical Design). The VS Code QNX extension can also upload on launch.

VM=${1:?usage: deploy.sh <vm-ip> [user]}
USER=${2:-root}
DEST=/tmp/haze
PROFILE=${BUILD_PROFILE:-debug}
CFG=x86_64-$PROFILE

ssh "$USER@$VM" "mkdir -p $DEST"
scp broker/build/$CFG/broker \
    sensor/build/$CFG/sensor \
    telemetry/build/$CFG/telemetry \
    faultinject/build/$CFG/faultinject \
    tools/broker_ping/build/$CFG/broker_ping \
    scripts/run_all.sh \
    "$USER@$VM:$DEST/"
echo "copied to $VM:$DEST"
