# Example: two Raspberry Pis carrying MQTT over RFCOMM

This example uses a main Raspberry Pi (`rpi`) with an existing Mosquitto broker and a second Raspberry Pi Zero W (`rpizw`). It is one application of the generic TCP relay; neither MQTT nor these board types are required by the relay itself.

## Layout

![MQTT setup and bidirectional message flow between the two relay roles](../docs/diagrams/rpi-mqtt-rfcomm-sequence.svg)

```mermaid
flowchart LR
    App[MQTT client on rpizw] <-->|local MQTT| LocalBroker[Optional Mosquitto on rpizw]
    LocalBroker <-->|TCP 127.0.0.1:1884| Near[lan2blue on rpizw]
    Near <-->|Bluetooth Classic RFCOMM| Far[blue2lan on rpi]
    Far <-->|TCP 127.0.0.1:1883| MainBroker[Existing Mosquitto on rpi]
```

`rpizw` can also run an application that connects directly to the relay's local TCP endpoint. In that case, no second Mosquitto broker is needed.

The application or local broker on `rpizw` is configured with the local TCP endpoint. The actual Bluetooth peer address and the main broker endpoint are settings of the relay roles, so the application does not need to know the remote device's address.

## Pair the Bluetooth controllers

On each device, run the pairing helper with the other device's Bluetooth controller address:

```sh
make pair PEER_MAC=<other-controller-address>
```

Follow the interactive passkey confirmation steps printed by the helper. Pair and trust both devices once, then disable discoverability and pairability.

## Start the relay roles

On `rpi`, connect the incoming RFCOMM stream to its existing broker:

```sh
./bin/rfcomm-tcp-bridge blue2lan \
  --peer <rpizw-controller-address> \
  --channel 4 \
  --tcp-host 127.0.0.1 \
  --tcp-port 1883
```

On `rpizw`, expose the local TCP endpoint and connect to `rpi`:

```sh
./bin/rfcomm-tcp-bridge lan2blue \
  --peer <rpi-controller-address> \
  --channel 4 \
  --listen-host 127.0.0.1 \
  --listen-port 1884
```

## Configure Mosquitto on rpzw

This section applies when applications on `rpzw` already publish to a local Mosquitto broker. The broker on `rpzw` becomes the MQTT bridge client: it connects to the local TCP endpoint provided by `lan2blue`, and the relay carries that MQTT session to the existing broker on `rpi`.

Reference fragments for both broker configurations are saved in [`mosquitto/`](mosquitto/): [main broker settings](mosquitto/main-broker-settings.example.conf), [remote broker settings](mosquitto/remote-broker-settings.example.conf), and the [RFCOMM bridge connection](mosquitto/rfcomm-bridge.example.conf). The broker settings files are references to merge into the existing configuration, not complete replacements for a distribution's Mosquitto configuration.

Confirm Mosquitto is installed and running on `rpzw`:

```sh
sudo systemctl enable --now mosquitto
systemctl is-active mosquitto
```

Check that `/etc/mosquitto/mosquitto.conf` includes the configuration directory:

```conf
include_dir /etc/mosquitto/conf.d
```

Install the bridge connection fragment on `rpzw`:

```sh
sudo install -m 0644 examples/mosquitto/rfcomm-bridge.example.conf \
  /etc/mosquitto/conf.d/rfcomm-bridge.conf
```

`address 127.0.0.1:1884` is the local TCP endpoint from `lan2blue`; it is not the remote broker address. `topic example/home/# both 1` forwards that topic tree in both directions at QoS 1. Replace the example topic root with the application's required filter. This topic mapping belongs to Mosquitto; the TCP/RFCOMM relay itself does not inspect topics.

With `notifications true`, Mosquitto publishes the connection state to `notification_topic` (`1` connected, `0` disconnected). `notifications_local_only false` also sends that notification across the broker bridge. The RFCOMM relay does not generate this status message.

If the main broker requires authentication, add `remote_username` and `remote_password` to this file and restrict the file's permissions so the password is readable only by the broker administrator. Configure suitable authentication and access controls on both brokers.

Restart the local broker and inspect its status/log if the bridge does not connect:

```sh
sudo systemctl restart mosquitto
systemctl is-active mosquitto
journalctl -u mosquitto -n 40 --no-pager
```

If there is no local broker on `rpzw`, point an MQTT client directly at `127.0.0.1:1884`; its MQTT session then terminates at the existing broker on `rpi`.

## Simple message check

Start the subscriber on `rpi` first:

```sh
mosquitto_sub -h 127.0.0.1 -t 'example/bridge/check' -v -C 1 -W 15
```

Then publish a non-retained message through the local broker on `rpzw`:

```sh
mosquitto_pub -h 127.0.0.1 -t 'example/bridge/check' -m 'hello-from-rpzw' -q 1
```

The subscriber on `rpi` should print the topic and payload. To check the reverse direction, subscribe on `rpzw`, then publish on `rpi` using the same harmless test topic. Use a dedicated test topic that cannot trigger application actions.
