# Generic TCP-over-Bluetooth RFCOMM byte relay

A small C++17 program that forwards TCP byte streams over Bluetooth Classic RFCOMM between two Linux hosts. The relay does not interpret the data carried over TCP. MQTT is one possible use; any TCP-based protocol can use the same transport.

## Architecture

```mermaid
flowchart LR
    Client[Local TCP client] <-->|TCP| Near[lan2blue role]
    Near <-->|Framed Bluetooth RFCOMM| Far[blue2lan role]
    Far <-->|TCP| Service[Existing TCP service]
```

| Role | Accepts | Connects to |
| --- | --- | --- |
| `blue2lan` | RFCOMM connections from the configured peer | A configured TCP service |
| `lan2blue` | Local TCP client connections | The configured RFCOMM peer |

The two roles run on separate Linux hosts. The relay carries bytes only; it does not provide a broker, select application topics, or require MQTT. If MQTT is used, configure the MQTT clients or brokers separately to use the TCP endpoints exposed by the relay.

See the [worked integration example](examples/README.md) for one possible MQTT deployment.

## Example message flow

![Example MQTT message flow through the TCP-over-RFCOMM relay](docs/diagrams/rpi-mqtt-rfcomm-sequence.svg)

Each accepted connection has its own upstream connection and bounded buffers. Multiple sessions are supported. The RFCOMM hop uses a small framing header so directional EOF can be conveyed without shutting down the Bluetooth socket.

## Requirements

- Linux with Bluetooth Classic and RFCOMM support
- BlueZ, its development headers/library, a C++17 compiler and Make
- Python 3 for the transport tests

On Debian-based systems:

```sh
sudo apt-get update
sudo apt-get install build-essential bluez libbluetooth-dev python3
```

## Build and test

```sh
make
./bin/rfcomm-tcp-bridge --help
make test
```

The transport tests run the real bridge programs with a loopback TCP substitute for the Bluetooth hop. They do not need Bluetooth hardware, pairing, an MQTT broker, privileged ports, or external network access.

An optional MQTT integration test is available when an anonymous broker is already listening locally:

```sh
make test-mqtt
```

It tests a QoS 1 round trip with a unique, non-retained test message. This test still substitutes loopback TCP for Bluetooth; it does not validate radio range or pairing.

## Pairing

Pair the two Bluetooth controllers once using BlueZ. Run the helper on each host with the other controller's Bluetooth MAC:

```sh
make pair PEER_MAC=AA:BB:CC:DD:EE:FF
```

Follow the printed `bluetoothctl` steps on both hosts and confirm that the displayed passkeys match. Pairing and trust are stored by BlueZ; the relay does not repeat pairing on every start. Keep discoverability and pairability off after pairing.

## Run

On the host that accepts Bluetooth connections, point `blue2lan` at the local TCP service:

```sh
./bin/rfcomm-tcp-bridge blue2lan \
  --peer AA:BB:CC:DD:EE:FF \
  --channel 4 \
  --tcp-host 127.0.0.1 \
  --tcp-port 9000
```

On the other host, expose a local TCP endpoint and connect to the first host:

```sh
./bin/rfcomm-tcp-bridge lan2blue \
  --peer 11:22:33:44:55:66 \
  --channel 4 \
  --listen-host 127.0.0.1 \
  --listen-port 9001
```

Configure the local TCP client to connect to `127.0.0.1:9001`. Replace the example controller addresses, channel and TCP endpoints with values for the two hosts and the service being carried. Keep the listener bound to loopback unless LAN clients should be able to use it.

Stop a foreground process with `Ctrl+C`.

## Options

```text
rfcomm-tcp-bridge {blue2lan|lan2blue} --peer MAC [options]
```

| Option | Default | Purpose |
| --- | --- | --- |
| `--peer` | Required | Allowed inbound controller for `blue2lan`; destination controller for `lan2blue` |
| `--channel` | `4` | RFCOMM channel, range 1–30; match on both hosts |
| `--security` | `high` | `high` or explicit compatibility option `medium` |
| `--tcp-host` | `127.0.0.1` | TCP destination for `blue2lan` |
| `--tcp-port` | `9000` | TCP destination port for `blue2lan` |
| `--listen-host` | `127.0.0.1` | TCP bind address for `lan2blue` |
| `--listen-port` | `9001` | TCP listening port for `lan2blue` |
| `--connect-timeout-ms` | `10000` | Connection deadline, range 100–60000 ms |
| `--stall-timeout-ms` | `30000` | Pending output/frame inactivity limit, range 100–600000 ms |
| `--buffer-bytes` | `65536` | Queue capacity per direction/session, range 1024–1048576 bytes |
| `--max-sessions` | `8` | Concurrent session limit, range 1–64 |
| `--test-link-port` | Disabled | Test-only loopback TCP substitute for the Bluetooth hop |

## Reliability

- Before forwarding application bytes, connection establishment is retried up to three times with short increasing pauses.
- After a connected session fails, the session endpoints close. A new client connection creates a new session; old application bytes are not replayed.
- The relay uses nonblocking I/O, bounded queues and backpressure. Pending writes and partial frames have inactivity deadlines.
- MQTT clients or other applications remain responsible for their own reconnect and session behavior.
- Logs report connection attempts, byte counts and close reasons; payloads are not logged.

An idle connection can remain open. The relay does not continuously stream application data when no bytes are available; the carried protocol may still send its own keepalives.

## GitHub Actions

The workflow builds and runs the loopback transport tests on x86_64 and ARM64 Linux runners for pushes, pull requests and manual workflow dispatch. It does not need Bluetooth hardware or an MQTT broker. A successful ARM64 CI run checks the target architecture, but deployment and physical radio acceptance still belong on the actual Linux hosts.

## License

This project is licensed under the MIT License. See [LICENSE](LICENSE).
