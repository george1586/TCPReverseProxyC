"""Linux integration tests. Own processes/ephemeral ports; no Docker dependency."""
import concurrent.futures
import contextlib
import os
from pathlib import Path
import select
import socket
import socketserver
import struct
import subprocess
import threading
import time
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def receive(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(min(65536, size - len(data)))
        if not chunk:
            raise AssertionError(f"Early EOF: {len(data)}/{size}")
        data.extend(chunk)
    return bytes(data)


@contextlib.contextmanager
def ports(count):
    sockets = [socket.socket() for _ in range(count)]
    try:
        for s in sockets:
            s.bind(('127.0.0.1', 0))
        yield [s.getsockname()[1] for s in sockets]
    finally:
        for s in sockets:
            s.close()


class Processes:
    def __init__(self):
        self.children = []

    def start(self, executable, *args):
        trace = tempfile.TemporaryFile()
        p = subprocess.Popen([str(ROOT / executable), *map(str, args)],
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=trace)
        p.trace = trace
        self.children.append(p)
        if not select.select([p.stdout], [], [], 5)[0]:
            raise AssertionError('Startup timeout: ' + executable)
        line = p.stdout.readline()
        if b'listening on' not in line:
            trace.seek(0)
            raise AssertionError(trace.read().decode())
        return p

    def close(self):
        for p in reversed(self.children):
            if p.poll() is None:
                p.terminate()
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
            p.stdout.close()
            p.trace.close()


class ProxyTests(unittest.TestCase):
    def setUp(self):
        self.processes = Processes()
        self.addCleanup(self.processes.close)
        with ports(4) as assigned:
            self.proxy_port, *backend_ports = assigned
        self.backends = [self.processes.start('server' + str(i), p)
                         for i, p in enumerate(backend_ports, 1)]
        self.proxy = self.processes.start('revproxy', self.proxy_port, '127.0.0.1',
                                         *[f'127.0.0.1:{p}' for p in backend_ports])

    def connect(self):
        s = socket.create_connection(('127.0.0.1', self.proxy_port), timeout=10)
        self.addCleanup(s.close)
        return s

    def test_isolation_and_binary_data(self):
        clients = [self.connect() for _ in range(9)]
        payloads = [bytes([i, 0, 255]) * 4096 for i in range(9)]
        for s, payload in zip(clients, payloads):
            s.sendall(payload)
        for s, payload in zip(clients, payloads):
            self.assertEqual(receive(s, len(payload)), payload)
            s.settimeout(.05)
            with self.assertRaises(socket.timeout):
                s.recv(1)  # No bytes from another client's stream.

    def test_large_transfer_slow_reader_and_half_close(self):
        s = self.connect()
        payload = os.urandom(4 * 1024 * 1024)

        def sender():
            s.sendall(payload)
            s.shutdown(socket.SHUT_WR)

        with concurrent.futures.ThreadPoolExecutor() as pool:
            sent = pool.submit(sender)
            time.sleep(.2)  # Force output queues/backpressure before reading.
            self.assertEqual(receive(s, len(payload)), payload)
            self.assertEqual(s.recv(1), b'')
            sent.result(timeout=10)

    def test_reset_and_backend_failure_do_not_kill_proxy(self):
        for _ in range(20):
            s = self.connect()
            s.sendall(b'abrupt disconnect' * 100)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            s.close()
        established = [self.connect() for _ in range(6)]
        for s in established:
            s.sendall(b'ready')
            self.assertEqual(receive(s, 5), b'ready')
        self.backends[0].terminate()
        self.backends[0].wait(timeout=3)
        succeeded = 0
        for s in established:
            try:
                s.sendall(b'alive')
                if receive(s, 5) == b'alive':
                    succeeded += 1
            except (OSError, AssertionError):
                pass  # Sessions on the terminated backend close; others survive.
            finally:
                s.close()
        self.assertGreater(succeeded, 0)
        self.assertIsNone(self.proxy.poll())

    def test_capacity_and_counter_cleanup(self):
        clients = []
        for index in range(100):
            s = self.connect()
            s.sendall(b'x')
            try:
                self.assertEqual(receive(s, 1), b'x')
            except OSError as error:
                for p in self.processes.children:
                    p.trace.seek(0)
                    print(p.args, p.trace.read().decode()[-1000:])
                raise AssertionError(f'Connection {index + 1}/100 failed') from error
            clients.append(s)
        extra = self.connect()
        try:
            extra.sendall(b'over limit')
            self.assertEqual(extra.recv(1), b'')
        except ConnectionResetError:
            pass
        for s in clients:
            s.shutdown(socket.SHUT_WR)
            self.assertEqual(s.recv(1), b'')
            s.close()
        # Complete teardown is asynchronous across the three event loops.
        deadline = time.monotonic() + 3
        while True:
            s = self.connect()
            try:
                s.sendall(b'reused')
                self.assertEqual(receive(s, 6), b'reused')
                break
            except (OSError, AssertionError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(.02)
            finally:
                s.close()


class TaggedBackend(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True


class TaggedHandler(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.sendall(self.server.tag)
        while self.request.recv(4096):
            pass


class SelectionTests(unittest.TestCase):
    def test_backend_half_close_keeps_client_upload_open(self):
        uploaded = bytearray()
        finished = threading.Event()

        class Handler(socketserver.BaseRequestHandler):
            def handle(self):
                self.request.sendall(b'backend finished writing')
                self.request.shutdown(socket.SHUT_WR)
                while True:
                    data = self.request.recv(4096)
                    if not data:
                        break
                    uploaded.extend(data)
                finished.set()

        server = TaggedBackend(('127.0.0.1', 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        processes = Processes()
        self.addCleanup(processes.close)
        with ports(1) as assigned:
            p = assigned[0]
        processes.start('revproxy', p, '127.0.0.1',
                        f'127.0.0.1:{server.server_address[1]}')
        with socket.create_connection(('127.0.0.1', p), timeout=5) as s:
            greeting = b'backend finished writing'
            self.assertEqual(receive(s, len(greeting)), greeting)
            self.assertEqual(s.recv(1), b'')
            payload = b'client can still upload after receiving EOF' * 4096
            s.sendall(payload)
            s.shutdown(socket.SHUT_WR)
            self.assertTrue(finished.wait(5))
            self.assertEqual(uploaded, payload)

    def test_least_connections_and_decrement(self):
        processes = Processes()
        self.addCleanup(processes.close)
        servers = []
        for i in range(3):
            server = TaggedBackend(('127.0.0.1', 0), TaggedHandler)
            server.tag = bytes([i])
            threading.Thread(target=server.serve_forever, daemon=True).start()
            self.addCleanup(server.server_close)
            self.addCleanup(server.shutdown)
            servers.append(server)
        with ports(1) as assigned:
            p = assigned[0]
        processes.start('revproxy', p, '127.0.0.1',
                        *[f'127.0.0.1:{s.server_address[1]}' for s in servers])

        def connect():
            s = socket.create_connection(('127.0.0.1', p), timeout=5)
            self.addCleanup(s.close)
            return s, receive(s, 1)[0]

        clients = [connect() for _ in range(6)]
        self.assertEqual([tag for _, tag in clients], [0, 1, 2, 0, 1, 2])
        # Empty backend 1 while keeping other backends loaded.
        for s, tag in clients:
            if tag == 1:
                s.shutdown(socket.SHUT_WR)
                self.assertEqual(s.recv(1), b'')
                s.close()
        time.sleep(.1)
        self.assertEqual(connect()[1], 1)
        self.assertEqual(connect()[1], 1)

    def test_no_available_backend(self):
        processes = Processes()
        self.addCleanup(processes.close)
        # Hold a port without listening: no unrelated service can take it.
        with ports(2) as assigned:
            target, p = assigned
        with socket.socket() as unavailable:
            unavailable.bind(('127.0.0.1', target))
            proxy = processes.start('revproxy', p, '127.0.0.1', f'127.0.0.1:{target}')
            with socket.create_connection(('127.0.0.1', p), timeout=3) as s:
                try:
                    self.assertEqual(s.recv(1), b'')
                except ConnectionResetError:
                    pass
            self.assertIsNone(proxy.poll())


if __name__ == '__main__':
    unittest.main(verbosity=2)
