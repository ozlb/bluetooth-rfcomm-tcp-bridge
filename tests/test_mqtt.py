"""Optional real MQTT 3.1.1/QoS1 round trip through both bridge processes.

Uses loopback instead of the radio link. Publishes only to a unique test topic.
Requires an anonymous local broker; never touches device command topics.
"""
import argparse
from contextlib import ExitStack
from pathlib import Path
import socket
import struct
import uuid
import test_bridge


def text(value):
    """Encode a string or byte sequence with MQTT's two-byte length prefix."""
    value = value.encode() if isinstance(value, str) else value
    return struct.pack('!H', len(value)) + value


def packet(sock, kind, body):
    """Write one MQTT control packet using the variable remaining-length field."""
    length = len(body)
    encoded = bytearray()
    # MQTT encodes remaining length as base-128 continuation bytes.
    while True:
        byte = length % 128
        length //= 128
        encoded.append(byte | (128 if length else 0))
        if not length:
            break
    sock.sendall(bytes([kind]) + encoded + body)


def exact(sock, length):
    """Read exactly length bytes or raise if the broker closes early."""
    result = bytearray()
    while len(result) < length:
        chunk = sock.recv(length - len(result))
        if not chunk:
            raise RuntimeError('Unexpected MQTT EOF')
        result.extend(chunk)
    return bytes(result)


def read(sock):
    """Read one MQTT control packet and return its type and body."""
    kind = exact(sock, 1)[0]
    length, multiplier = 0, 1
    for _ in range(4):
        byte = exact(sock, 1)[0]
        length += (byte & 127) * multiplier
        if not byte & 128:
            return kind, exact(sock, length)
        multiplier *= 128
    raise RuntimeError('Invalid MQTT remaining length')


def connect(port, client):
    """Open a local MQTT 3.1.1 connection and verify the broker's CONNACK."""
    sock = socket.create_connection(('127.0.0.1', port), timeout=10)
    # CONNECT flags request a clean session and use a short keepalive for this test.
    packet(sock, 0x10, text('MQTT') + b'\x04\x02\x00\x1e' + text(client))
    assert read(sock) == (0x20, b'\x00\x00'), 'MQTT connection rejected'
    return sock


def main():
    """Run a QoS 1 publish/subscribe round trip through the loopback relay."""
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', required=True)
    parser.add_argument('--broker-port', type=int, default=1883)
    args = parser.parse_args()
    test_bridge.BINARY = Path(args.binary).resolve()
    topic = 'bridge-test/' + uuid.uuid4().hex
    payload = bytes(range(256)) * 256  # 64 KiB binary MQTT payload.
    link, front = test_bridge.unused_port(), test_bridge.unused_port()
    with ExitStack() as stack:
        # Both processes use the real RFCOMM frame protocol over loopback TCP here.
        for options in [
            ('blue2lan', '--test-link-port', link, '--tcp-port', args.broker_port),
            ('lan2blue', '--test-link-port', link, '--listen-port', front),
        ]:
            process = test_bridge.Process(*options)
            stack.callback(process.close)
            process.wait_listening()
        subscriber = connect(front, 'bt-sub-' + uuid.uuid4().hex[:12])
        stack.callback(subscriber.close)
        # Subscribe before publishing to avoid racing the broker delivery.
        packet(subscriber, 0x82, b'\x00\x01' + text(topic) + b'\x01')
        assert read(subscriber) == (0x90, b'\x00\x01\x01'), 'SUBACK mismatch'
        publisher = connect(front, 'bt-pub-' + uuid.uuid4().hex[:12])
        stack.callback(publisher.close)
        packet(publisher, 0x32, text(topic) + b'\x00\x02' + payload)
        assert read(publisher) == (0x40, b'\x00\x02'), 'PUBACK mismatch'
        kind, body = read(subscriber)
        assert kind == 0x32, 'Expected QoS1 PUBLISH'
        topic_size = struct.unpack('!H', body[:2])[0]
        assert body[2:2 + topic_size].decode() == topic
        message_id = body[2 + topic_size:4 + topic_size]
        assert body[4 + topic_size:] == payload, 'Binary payload changed'
        packet(subscriber, 0x40, message_id)
        for sock in [publisher, subscriber]:
            packet(sock, 0xe0, b'')
        print('PASS: real broker, two bridge processes, MQTT QoS1, 64 KiB exact binary round trip')
        print('Unique non-retained test topic:', topic)


if __name__ == '__main__':
    main()
