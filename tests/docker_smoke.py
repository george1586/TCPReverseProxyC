"""End-to-end MVP demo. Run on Windows or Linux with Python 3 and Docker.

Uses an isolated Compose project and free host port; removes only its own
containers/network on exit. Requires a running Docker Desktop/Engine.
"""
import os
from pathlib import Path
import re
import socket
import subprocess
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]


def main():
    with socket.socket() as reserved:
        reserved.bind(('127.0.0.1', 0))
        port = reserved.getsockname()[1]
    project = 'tcp-mvp-test-' + uuid.uuid4().hex[:8]
    env = {**os.environ, 'PROXY_PORT': str(port)}

    def compose(*args):
        result = subprocess.run(['docker', 'compose', '-p', project, *args],
                                cwd=ROOT, env=env, capture_output=True, text=True, timeout=240)
        if result.returncode:
            raise RuntimeError(f'Compose {args}:\n{result.stdout}\n{result.stderr}')
        return result.stdout

    def wait_health(backend, state, count=1):
        text = f'health backend={backend}:349{backend[-1]} state={state}'
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            log = compose('logs', '--no-color', 'proxy')
            if log.count(text) >= count:
                return
            time.sleep(.2)
        raise AssertionError(f'Missing transition {text}:\n{log}')

    def requests(count):
        for _ in range(count):
            payload = os.urandom(65536)
            with socket.create_connection(('127.0.0.1', port), timeout=5) as s:
                s.sendall(payload)
                s.shutdown(socket.SHUT_WR)
                echoed = bytearray()
                while True:
                    block = s.recv(65536)
                    if not block:
                        break
                    echoed.extend(block)
                if echoed != payload:
                    raise AssertionError('Echo data mismatch')
        log = compose('logs', '--no-color', 'proxy')
        return re.findall(r'assigned connection=\d+ backend=(\S+)', log)[-count:]

    try:
        print(f'Starting isolated Compose project {project}, host port {port}', flush=True)
        compose('up', '-d', '--build', 'proxy')
        proxy_id = compose('ps', '-q', 'proxy').strip()
        for name in ('backend1', 'backend2', 'backend3'):
            wait_health(name, 'UP')
        expected = ['backend1:3491', 'backend2:3492', 'backend3:3493']
        selected = requests(6)
        assert selected == expected * 2, selected
        print('PASS: round-robin across all three Docker backends; binary echo intact', flush=True)

        compose('stop', 'backend2')
        wait_health('backend2', 'DOWN')  # No client request triggers this transition.
        selected = requests(8)
        assert selected == ['backend1:3491', 'backend3:3493'] * 4, selected
        print('PASS: periodic health checks exclude stopped backend2', flush=True)

        compose('start', 'backend2')
        wait_health('backend2', 'UP', count=2)
        selected = requests(6)
        assert selected == expected * 2, selected
        assert compose('ps', '-q', 'proxy').strip() == proxy_id
        print('PASS: backend2 rejoined rotation; proxy container was never restarted', flush=True)
    except Exception:
        print(compose('logs', '--no-color', '--tail', '60'))
        raise
    finally:
        compose('down', '--remove-orphans')


if __name__ == '__main__':
    main()
