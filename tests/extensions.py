"""Grade-10 feature acceptance tests; run on Linux with built executables."""
import os
from pathlib import Path
import select
import signal
import socket
import socketserver
import ssl
import tempfile
import threading
import time
import unittest

from integration import Processes, TaggedBackend, ports, receive, wait_log
from generate_certs import generate


class EchoTaggedHandler(socketserver.BaseRequestHandler):
    def handle(self):
        try:
            self.request.sendall(self.server.tag)
            while True:
                data = self.request.recv(65536)
                if not data:
                    break
                self.request.sendall(data)
        except OSError:
            pass


class Extensions(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.certdir = tempfile.TemporaryDirectory()
        cls.cert, cls.key = generate(cls.certdir.name, 'first')
        cls.cert2, cls.key2 = generate(cls.certdir.name, 'second')

    @classmethod
    def tearDownClass(cls):
        cls.certdir.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name) / 'proxy.conf'
        self.processes = Processes()
        self.servers = []
        self.addCleanup(self.cleanup)
        for i in range(3):
            server = TaggedBackend(('127.0.0.1', 0), EchoTaggedHandler)
            server.tag = bytes([i])
            threading.Thread(target=server.serve_forever, daemon=True).start()
            self.servers.append(server)
        with ports(1) as assigned:
            self.port = assigned[0]
        self.settings = dict(listen_host='127.0.0.1', listen_port=self.port,
                             health_interval_ms=100, health_timeout_ms=100,
                             backend=[f'127.0.0.1:{s.server_address[1]}' for s in self.servers])
        self.applied = self.rejected = 0

    def cleanup(self):
        self.processes.close()
        for server in self.servers:
            if server:
                server.shutdown()
                server.server_close()

    def write(self, **changes):
        self.settings.update(changes)
        lines = []
        for key, value in self.settings.items():
            for item in value if isinstance(value, list) else [value]:
                lines.append(f'{key}={item}')
        temporary = self.path.with_suffix('.new')
        temporary.write_text('\n'.join(lines) + '\n')
        temporary.replace(self.path)

    def start(self, **changes):
        self.write(**changes)
        self.proxy = self.processes.start('revproxy', '--config', self.path)

    def reload(self, **changes):
        self.write(**changes)
        self.proxy.send_signal(signal.SIGHUP)
        self.applied += 1
        wait_log(self.proxy, 'reload applied', self.applied)

    def connect(self, source='127.0.0.1', context=None):
        s = socket.socket()
        self.addCleanup(s.close)
        s.settimeout(5)
        s.bind((source, 0))
        s.connect(('127.0.0.1', self.port))
        if context:
            s = context.wrap_socket(s, server_hostname='localhost')
            self.addCleanup(s.close)
        return s

    def tagged(self, source='127.0.0.1'):
        s = self.connect(source)
        tag = receive(s, 1)[0]
        s.shutdown(socket.SHUT_WR)
        self.assertEqual(s.recv(1), b'')
        s.close()
        return tag

    def rejected_connection(self, source='127.0.0.1'):
        with self.connect(source) as s:
            try:
                self.assertEqual(s.recv(1), b'')
            except ConnectionResetError:
                pass

    def echo_backend(self):
        with ports(1) as assigned:
            p = assigned[0]
        self.processes.start('server1', p)
        return [f'127.0.0.1:{p}']

    def test_sticky_reconnects_and_separate_ips(self):
        self.start(sticky_seconds=30)
        self.assertEqual([self.tagged() for _ in range(5)], [0]*5)
        self.assertEqual(self.tagged('127.0.0.2'), 1)
        self.assertEqual(self.tagged(), 0)

    def test_sticky_expiry(self):
        self.start(sticky_seconds=1)
        self.assertEqual(self.tagged(), 0)
        time.sleep(1.1)
        self.assertEqual(self.tagged(), 1)

    def test_sticky_fallback_when_backend_is_down(self):
        self.start(sticky_seconds=30)
        self.assertEqual(self.tagged(), 0)
        p = self.servers[0].server_address[1]
        self.servers[0].shutdown()
        self.servers[0].server_close()
        self.servers[0] = None
        wait_log(self.proxy, f'backend=127.0.0.1:{p} state=DOWN')
        self.assertEqual(self.tagged(), 1)
        self.assertEqual(self.tagged(), 1)

    def test_cidr_blocking_and_unblocked_ip(self):
        self.start(blocked_ip=['127.0.0.0/30'])
        self.rejected_connection()
        self.rejected_connection('127.0.0.2')
        self.assertEqual(self.tagged('127.0.0.4'), 0)
        wait_log(self.proxy, 'rejected reason=blocked-ip', 2)

    def test_token_bucket_refill_and_independent_ips(self):
        self.start(rate_per_second=2, rate_burst=2)
        self.tagged()
        self.tagged()
        self.rejected_connection()
        self.assertEqual(self.tagged('127.0.0.2'), 2)
        wait_log(self.proxy, 'rejected reason=rate-limit')
        time.sleep(.6)
        self.tagged()

    def test_reload_preserves_sessions_and_drains_removed_backend(self):
        self.start()
        existing = self.connect()
        self.assertEqual(receive(existing, 1), b'\0')
        self.reload(backend=[self.settings['backend'][2]], algorithm='least-connections')
        existing.sendall(b'still connected')
        self.assertEqual(receive(existing, 15), b'still connected')
        self.assertEqual(self.tagged(), 2)
        self.assertIsNone(self.proxy.poll())

    def test_reload_ip_block_affects_new_sessions_only(self):
        self.start()
        existing = self.connect()
        receive(existing, 1)
        self.reload(blocked_ip=['127.0.0.1'])
        self.rejected_connection()
        existing.sendall(b'existing')
        self.assertEqual(receive(existing, 8), b'existing')
        self.reload(blocked_ip=[])
        self.tagged()

    def test_reload_readded_backend_counts_sessions_that_are_still_alive(self):
        self.start(algorithm='least-connections')
        first, second = self.connect(), self.connect()
        self.assertEqual(receive(first, 1), b'\0')
        self.assertEqual(receive(second, 1), b'\1')
        original = list(self.settings['backend'])
        self.reload(backend=original[1:])
        self.reload(backend=original)
        # Backend 0 still owns first, backend 1 still owns second, backend 2 is idle.
        self.assertEqual(self.tagged(), 2)

    def test_reload_same_rate_policy_does_not_reset_tokens(self):
        self.start(rate_per_second=1, rate_burst=1)
        self.tagged()
        self.reload(algorithm='least-connections')
        self.rejected_connection()
        wait_log(self.proxy, 'rejected reason=rate-limit')

    def test_invalid_reload_is_atomic(self):
        self.start()
        original = self.path.read_text()
        cases = ['algorithm=invalid', 'blocked_ip=not-an-ip', 'unknown_key=1',
                 f'listen_port={self.port+1 if self.port<65535 else self.port-1}',
                 'tls_cert=missing.crt\ntls_key=missing.key',
                 'tls_cert=' + str(self.cert) + '\ntls_key=' + str(self.key2)]
        # Replace existing listener/algorithm keys to test immutability/validation.
        for case in cases:
            with self.subTest(case=case):
                lines = [line for line in original.splitlines() if not line.startswith(case.split('=')[0]+'=')]
                self.path.write_text('\n'.join(lines)+'\n'+case+'\n')
                self.proxy.send_signal(signal.SIGHUP)
                self.rejected += 1
                wait_log(self.proxy, 'reload rejected:', self.rejected)
                self.tagged()
        self.assertIsNone(self.proxy.poll())

    def test_tls_verified_binary_transfer_and_close_notify(self):
        self.start(backend=self.echo_backend(), tls_cert=self.cert, tls_key=self.key)
        context = ssl.create_default_context(cafile=str(self.cert))
        s = self.connect(context=context)
        self.assertIn(s.version(), ('TLSv1.2', 'TLSv1.3'))
        payload = os.urandom(4*1024*1024)
        sent, result = 0, bytearray()
        s.setblocking(False)
        deadline = time.monotonic()+15
        while len(result) < len(payload):
            self.assertLess(time.monotonic(), deadline, 'TLS transfer stalled')
            readable, writable, _ = select.select([s], [s] if sent<len(payload) else [], [], .1)
            if writable:
                try:
                    sent += s.send(payload[sent:sent+16384])
                except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
                    pass
            if readable or s.pending():
                try:
                    chunk = s.recv(65536)
                    self.assertTrue(chunk)
                    result.extend(chunk)
                except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
                    pass
        self.assertEqual(result, payload)
        s.settimeout(5)
        s.unwrap().close()

    def test_tls_untrusted_and_plaintext_clients_rejected(self):
        self.start(backend=self.echo_backend(), tls_cert=self.cert, tls_key=self.key)
        with self.assertRaises(ssl.SSLError):
            self.connect(context=ssl.create_default_context())
        with self.connect() as plain:
            plain.sendall(b'not a TLS handshake\n')
            try:
                self.assertEqual(plain.recv(1), b'')
            except ConnectionResetError:
                pass
        self.assertIsNone(self.proxy.poll())

    def test_tls_handshake_timeout(self):
        self.start(backend=self.echo_backend(), tls_cert=self.cert, tls_key=self.key,
                   handshake_timeout_ms=200)
        with self.connect() as stalled:
            self.assertEqual(stalled.recv(1), b'')
        wait_log(self.proxy, 'tls handshake timeout')

    def test_reload_enables_tls_without_interrupting_plain_session(self):
        self.start(backend=self.echo_backend())
        plain = self.connect()
        plain.sendall(b'plain')
        self.assertEqual(receive(plain, 5), b'plain')
        self.reload(tls_cert=self.cert, tls_key=self.key)
        secure = self.connect(context=ssl.create_default_context(cafile=str(self.cert)))
        for s in (plain, secure):
            s.sendall(b'same listener')
            self.assertEqual(receive(s, 13), b'same listener')
        secure.unwrap().close()

    def test_tls_certificate_reload_keeps_existing_session(self):
        self.start(backend=self.echo_backend(), tls_cert=self.cert, tls_key=self.key)
        first = self.connect(context=ssl.create_default_context(cafile=str(self.cert)))
        old_cert = first.getpeercert(binary_form=True)
        self.reload(tls_cert=self.cert2, tls_key=self.key2)
        second = self.connect(context=ssl.create_default_context(cafile=str(self.cert2)))
        self.assertNotEqual(old_cert, second.getpeercert(binary_form=True))
        for s in (first, second):
            s.sendall(b'certificate rotation')
            self.assertEqual(receive(s, 20), b'certificate rotation')
            s.unwrap().close()


if __name__ == '__main__':
    unittest.main(verbosity=2)
