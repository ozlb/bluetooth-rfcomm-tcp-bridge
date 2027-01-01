#!/bin/sh
set -eu

# Require the other controller's address so pairing instructions are specific.
if [ "$#" -ne 1 ]; then
	echo "Usage: make pair PEER_MAC=AA:BB:CC:DD:EE:FF" >&2
	exit 2
fi

peer_mac=$1
# Reject malformed addresses before changing the local Bluetooth discoverability.
if ! printf '%s\n' "$peer_mac" | grep -Eq '^([[:xdigit:]]{2}:){5}[[:xdigit:]]{2}$'; then
	echo "Invalid Bluetooth MAC address: $peer_mac" >&2
	exit 2
fi

# Pairing is interactive because both hosts must confirm the same passkey.
bluetoothctl power on
bluetoothctl pairable on
bluetoothctl discoverable on

cat <<EOF
Pairing is a one-time Bluetooth setup. Run this target on both Pis, using the
other Pi's Bluetooth controller MAC. Keep both bluetoothctl sessions open.

At each prompt, enter:
  agent off
  agent DisplayYesNo
  default-agent

On one Pi only, enter:
  scan on
  pair $peer_mac

Compare the displayed passkeys on both Pis and answer yes only when they match.
Then enter on both Pis:
  trust <other Pi Bluetooth MAC>
  scan off
  pairable off
  discoverable off
  quit

Starting interactive bluetoothctl now.
EOF

exec bluetoothctl
