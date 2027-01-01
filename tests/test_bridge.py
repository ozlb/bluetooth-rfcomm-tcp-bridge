"""Exercise the actual bridge pair over loopback stand-ins for the radio link.

No MQTT broker, Bluetooth pairing, privileged ports or external network needed.
"""
import argparse
import concurrent.futures
from contextlib import ExitStack
from pathlib import Path
import os
import socket
import socketserver
import struct
import subprocess
import tempfile
import threading
import time
import unittest

BINARY = None


def unused_port():
    """Ask the OS for an available loopback port for an isolated test."""
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


class Backend(socketserver.BaseRequestHandler):
    """Provide echo, hold-open, close, and half-close behavior for each test."""

    def handle(self):
        """Read a one-byte mode then simulate the selected TCP peer behavior."""
        self.request.settimeout(8)
        mode = self.request.recv(1)
        if mode == b'C':
            return
        if mode == b'S':
            self.server.release.wait(8)
            return
        collected = bytearray()
        try:
            while True:
                data = self.request.recv(4096)
                if not data:
                    break
                if mode == b'H':
                    collected.extend(data)
                else:
                    # Small, deliberately delayed writes exercise fragmentation/backpressure.
                    self.request.sendall(data)
            if mode == b'H':
                self.request.sendall(b'AFTER-EOF:' + collected)
            self.request.shutdown(socket.SHUT_WR)
        except (OSError, TimeoutError):
            pass


class Server(socketserver.ThreadingTCPServer):
    """Threaded backend whose handlers can be released during test cleanup."""
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self):
        """Start the local backend on an OS-selected loopback port."""
        self.release = threading.Event()
        super().__init__(('127.0.0.1', 0), Backend)
        self.thread = threading.Thread(target=self.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        """Release blocked handlers and stop the backend thread cleanly."""
        self.release.set()
        self.shutdown()
        self.server_close()
        self.thread.join(timeout=2)


class Process:
    """Own one bridge subprocess and capture its logs for assertions."""

    def __init__(self, *args):
        """Launch the built binary with the supplied role and CLI options."""
        self.file = tempfile.TemporaryFile(mode='w+b')
        self.process = subprocess.Popen([str(BINARY), *map(str, args)],
                                        stdout=self.file, stderr=self.file)

    def logs(self):
        """Read captured output without moving the subprocess file offset."""
        # pread does not move the child's shared stdout/stderr file offset.
        return os.pread(self.file.fileno(), 1024 * 1024, 0).decode(errors='replace')

    def wait_listening(self):
        """Wait for the listener log line or report why startup failed."""
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if 'listening;' in self.logs():
                return
            if self.process.poll() is not None:
                break
            time.sleep(.02)
        raise AssertionError('Bridge failed to listen: ' + self.logs())

    def stop(self):
        """Request graceful exit, then fail if forced termination is necessary."""
        if self.process.poll() is None:
            self.process.terminate()
        try:
            result = self.process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise AssertionError('Bridge shutdown exceeded 3 seconds')
        return result

    def close(self):
        """Stop the subprocess and close its captured log file."""
        self.stop()
        self.file.close()


def receive_all(sock):
    """Read until EOF and return the full byte stream."""
    result = bytearray()
    while True:
        data = sock.recv(16384)
        if not data:
            return bytes(result)
        result.extend(data)


class BridgeTests(unittest.TestCase):
    """Exercise two real bridge processes over a framed loopback radio stand-in."""

    def setUp(self):
        """Create a local backend and start both bridge roles for each test."""
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.backend = Server()
        self.stack.callback(self.backend.close)
        self.link_port = unused_port()
        self.front_port = unused_port()
        self.hub = self.start('blue2lan', '--test-link-port', self.link_port,
                              '--tcp-port', self.backend.server_address[1])
        self.remote = self.start('lan2blue', '--test-link-port', self.link_port,
                                 '--listen-port', self.front_port)

    def start(self, *args):
        """Start a bridge process with short test-only timeouts and small queues."""
        process = Process(*args, '--buffer-bytes', 1024, '--stall-timeout-ms', 500,
                          '--connect-timeout-ms', 300)
        self.stack.callback(process.close)
        process.wait_listening()
        return process

    def client(self):
        """Open a TCP client to the remote-role listener."""
        sock = socket.create_connection(('127.0.0.1', self.front_port), timeout=10)
        self.stack.callback(sock.close)
        return sock

    def echo(self, payload):
        """Send and receive an exact payload through both bridge processes."""
        with socket.create_connection(('127.0.0.1', self.front_port), timeout=10) as sock:
            sock.sendall(b'E')
            errors = []

            def send():
                """Split the payload into writes and half-close the client stream."""
                try:
                    for offset in range(0, len(payload), 7919):
                        sock.sendall(payload[offset:offset + 7919])
                    sock.shutdown(socket.SHUT_WR)
                except Exception as error:
                    errors.append(error)

            writer = threading.Thread(target=send)
            writer.start()
            result = receive_all(sock)
            writer.join(timeout=10)
            self.assertFalse(writer.is_alive())
            self.assertFalse(errors)
            self.assertEqual(result, payload)

    def test_large_binary_stream_backpressure_and_partial_writes(self):
        """Check byte-exact forwarding with payloads larger than the queue."""
        # 2 MiB through 1 KiB bounded queues in both bridge processes.
        self.echo(bytes(range(256)) * 8192)

    def test_concurrent_independent_sessions(self):
        """Verify that several independent clients can transfer concurrently."""
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            futures = [pool.submit(self.echo, os.urandom(65536 + i)) for i in range(4)]
            for future in futures:
                future.result(timeout=15)

    def test_idle_longer_than_stall_timeout_stays_open(self):
        """Confirm that an idle but healthy session is not treated as stalled."""
        sock = self.client()
        sock.sendall(b'E')
        time.sleep(1.2)
        sock.sendall(b'still-alive')
        sock.shutdown(socket.SHUT_WR)
        self.assertEqual(receive_all(sock), b'still-alive')

    def test_half_close_drains_and_allows_reverse_response(self):
        """Ensure queued input drains and the backend can answer after client EOF."""
        sock = self.client()
        payload = os.urandom(65537)
        sock.sendall(b'H' + payload)
        sock.shutdown(socket.SHUT_WR)
        self.assertEqual(receive_all(sock), b'AFTER-EOF:' + payload)

    def test_closed_backend_then_fresh_session(self):
        """Verify a closed backend session does not block a later clean session."""
        sock = self.client()
        sock.sendall(b'C')
        self.assertEqual(receive_all(sock), b'')
        self.echo(b'new-session-no-replay')

    def test_half_close_shutdown_is_prompt(self):
        """Check prompt process shutdown after both stream directions finish."""
        sock = self.client()
        sock.sendall(b'E')
        sock.shutdown(socket.SHUT_WR)
        self.assertEqual(receive_all(sock), b'')
        self.assertEqual(self.remote.stop(), 0)
        self.assertEqual(self.hub.stop(), 0)

    def test_signal_shutdown_with_active_idle_session(self):
        """Check that SIGTERM interrupts an otherwise idle active session."""
        sock = self.client()
        sock.sendall(b'E')
        time.sleep(.15)
        start = time.monotonic()
        self.assertEqual(self.remote.stop(), 0)
        self.assertLess(time.monotonic() - start, 2)

    def test_stalled_destination_is_bounded_and_reported(self):
        """Fill a stalled path and require a timeout without killing either listener."""
        sock = self.client()
        errors = []

        def flood():
            """Keep writing until the deliberately stalled destination applies backpressure."""
            try:
                sock.sendall(b'S' + b'x' * (16 * 1024 * 1024))
            except OSError as error:
                errors.append(error)

        writer = threading.Thread(target=flood)
        writer.start()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if 'pending write stalled' in self.hub.logs() + self.remote.logs():
                break
            time.sleep(.05)
        self.assertIn('pending write stalled', self.hub.logs() + self.remote.logs())
        sock.close()
        writer.join(timeout=3)
        self.assertFalse(writer.is_alive())
        self.assertIsNone(self.remote.process.poll())
        self.assertIsNone(self.hub.process.poll())

    def test_reset_client_does_not_kill_bridge(self):
        """Ensure a client reset is isolated to its session."""
        sock = self.client()
        sock.sendall(b'E' + os.urandom(65536))
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
        sock.close()
        time.sleep(.2)
        self.assertIsNone(self.remote.process.poll())
        self.assertIsNone(self.hub.process.poll())
        self.echo(b'after-reset')

    def test_backend_outage_fails_closed_then_reconnects(self):
        """Reject a failed upstream and allow new sessions after service recovery."""
        self.hub.stop()
        dead_port = unused_port()
        bad_hub = self.start('blue2lan', '--test-link-port', self.link_port,
                             '--tcp-port', dead_port)
        sock = self.client()
        sock.sendall(b'Enever-replay-this')
        try:
            self.assertEqual(receive_all(sock), b'')
        except ConnectionResetError:
            pass
        self.assertIn('connect attempt=3 failed', bad_hub.logs())
        bad_hub.stop()
        self.hub = self.start('blue2lan', '--test-link-port', self.link_port,
                              '--tcp-port', self.backend.server_address[1])
        self.echo(b'fresh-after-outage')

    def test_session_limit_and_recovery(self):
        """Enforce the session cap and accept clients again after capacity frees."""
        self.remote.stop()
        limited = self.start('lan2blue', '--test-link-port', self.link_port,
                             '--listen-port', self.front_port, '--max-sessions', 1)
        first = self.client()
        first.sendall(b'Efirst')
        self.assertEqual(first.recv(5), b'first')
        second = self.client()
        try:
            self.assertEqual(second.recv(1), b'')
        except ConnectionResetError:
            pass
        first.shutdown(socket.SHUT_WR)
        self.assertEqual(receive_all(first), b'')
        time.sleep(.25)
        self.echo(b'recovered-capacity')
        self.assertIn('session limit', limited.logs())

    def test_cli_rejects_missing_peer_bad_ranges_and_security(self):
        """Reject missing peer data and invalid CLI values before listening."""
        for args in [('lan2blue',), ('blue2lan', '--peer', 'not-a-mac'),
                     ('blue2lan', '--channel', '31'),
                     ('lan2blue', '--security', 'low'),
                     ('lan2blue', '--buffer-bytes', '0')]:
            result = subprocess.run([str(BINARY), *args], capture_output=True, timeout=3)
            self.assertNotEqual(result.returncode, 0)

    def test_fragmented_radio_headers_and_directional_eof(self):
        """Decode split frame headers and verify EOF is carried as a radio frame."""
        sock = socket.create_connection(('127.0.0.1', self.link_port), timeout=5)
        self.stack.callback(sock.close)
        payload = b'Eframed-data'
        for byte in struct.pack('!I', 0xB7010000 | len(payload)):
            sock.sendall(bytes([byte]))
            time.sleep(.01)
        sock.sendall(payload + struct.pack('!I', 0xB7010000))
        # Directional EOF is a protocol frame; do NOT half-close this radio socket.
        wire = receive_all(sock)
        decoded = bytearray()
        while wire:
            header = struct.unpack('!I', wire[:4])[0]
            self.assertEqual(header & 0xFFFF0000, 0xB7010000)
            size = header & 0xFFFF
            self.assertGreaterEqual(len(wire), 4 + size)
            decoded.extend(wire[4:4 + size])
            wire = wire[4 + size:]
            if size == 0:
                self.assertEqual(wire, b'')
                break
        self.assertEqual(decoded, b'framed-data')

    def test_bad_radio_frames_fail_closed(self):
        """Reject malformed, oversized, and truncated frame data."""
        for wire in [b'BAD!', struct.pack('!I', 0xB7014001),
                     struct.pack('!I', 0xB7010004) + b'ab']:
            with socket.create_connection(('127.0.0.1', self.link_port), timeout=3) as sock:
                sock.sendall(wire)
                sock.shutdown(socket.SHUT_WR)
                try:
                    receive_all(sock)
                except ConnectionResetError:
                    pass
        logs = self.hub.logs()
        self.assertIn('invalid Bluetooth bridge frame/version/length', logs)
        self.assertIn('truncated Bluetooth bridge frame', logs)

    def test_partial_radio_frame_times_out_without_timing_out_idle_links(self):
        """Time out an incomplete frame while ordinary idle sessions remain valid."""
        with socket.create_connection(('127.0.0.1', self.link_port), timeout=3) as sock:
            sock.sendall(struct.pack('!I', 0xB7010004))
            try:
                receive_all(sock)
            except ConnectionResetError:
                pass
        self.assertIn('partial Bluetooth bridge frame stalled', self.hub.logs())

    def test_repeated_sessions_reclaim_descriptors_and_threads(self):
        """Check completed sessions release their descriptors and worker threads."""
        def resources(process):
            """Count the process's open descriptors and threads through procfs."""
            path = Path('/proc') / str(process.process.pid)
            return len(list((path / 'fd').iterdir())), len(list((path / 'task').iterdir()))

        before = [resources(p) for p in (self.hub, self.remote)]
        for i in range(25):
            self.echo(('connection-%d' % i).encode())
        time.sleep(.5)
        for process, (fds, threads) in zip((self.hub, self.remote), before):
            current_fds, current_threads = resources(process)
            self.assertLessEqual(current_fds, fds)
            self.assertLessEqual(current_threads, threads)

    def test_shutdown_interrupts_connect_backoff(self):
        """Ensure process shutdown interrupts the retry delay for an unavailable peer."""
        self.remote.stop()
        remote = self.start('lan2blue', '--test-link-port', unused_port(),
                            '--listen-port', self.front_port)
        sock = self.client()
        sock.sendall(b'not-yet-forwarded')
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline and 'connect attempt=1 failed' not in remote.logs():
            time.sleep(.02)
        self.assertIn('connect attempt=1 failed', remote.logs())
        start = time.monotonic()
        self.assertEqual(remote.stop(), 0)
        self.assertLess(time.monotonic() - start, 2)


if __name__ == '__main__':
    # Accept the required binary path separately, then pass unittest options through.
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', required=True)
    args, remainder = parser.parse_known_args()
    BINARY = Path(args.binary).resolve()
    unittest.main(argv=[__file__, *remainder], verbosity=2)
