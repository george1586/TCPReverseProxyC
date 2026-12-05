"""Docker acceptance demo for TLS, sticky, rate limiting and live reload.

Uses temporary configuration/certificates and its own Compose project. Does not
edit the repository configs or stop the user's running containers.
"""
import json
import os
from pathlib import Path
import re
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]


def main():
    project = 'tcp-features-' + uuid.uuid4().hex[:8]
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        configs, certs = folder/'config', folder/'certs'
        configs.mkdir()
        certs.mkdir()
        for name in ('proxy.conf', 'proxy-tls.conf'):
            shutil.copyfile(ROOT/'config'/name, configs/name)
        override = folder/'override.json'

        def mount(source, target):
            return dict(type='bind', source=str(source.resolve()), target=target, read_only=True)

        override.write_text(json.dumps(dict(services={
            'proxy': dict(volumes=[mount(configs, '/app/config')]),
            'proxy-tls': dict(volumes=[mount(configs, '/app/config'), mount(certs, '/app/certs')]),
            'certs': dict(volumes=[dict(type='bind', source=str(certs.resolve()), target='/certs')])})))
        reserved = [socket.socket(), socket.socket()]
        for s in reserved:
            s.bind(('127.0.0.1', 0))
        plain_port, tls_port = [s.getsockname()[1] for s in reserved]
        for s in reserved:
            s.close()
        env = {**os.environ, 'PROXY_PORT': str(plain_port), 'TLS_PORT': str(tls_port)}

        def compose(*args):
            result = subprocess.run(['docker', 'compose', '-f', str(ROOT/'compose.yaml'), '-f', str(override),
                                     '-p', project, '--profile', 'tls', '--profile', 'tools', *args],
                                    cwd=ROOT, env=env, text=True, capture_output=True, timeout=240)
            if result.returncode:
                raise RuntimeError(f'{args}:\n{result.stdout}\n{result.stderr}')
            return result.stdout

        def wait_log(service, text, count=1):
            deadline = time.monotonic()+20
            while time.monotonic()<deadline:
                log = compose('logs', '--no-color', service)
                if log.count(text)>=count:
                    return
                time.sleep(.1)
            raise AssertionError(f'Missing {text}: {log}')

        def write(name, text):
            temp = configs/(name+'.new')
            temp.write_text(text)
            temp.replace(configs/name)

        def echo(s):
            data = os.urandom(8192)
            s.sendall(data)
            result = bytearray()
            while len(result)<len(data):
                block = s.recv(len(data)-len(result))
                assert block, 'unexpected EOF'
                result.extend(block)
            assert result == data

        def tls_connect(cafile):
            raw = socket.create_connection(('127.0.0.1', tls_port), timeout=5)
            try:
                return ssl.create_default_context(cafile=str(cafile)).wrap_socket(raw, server_hostname='localhost')
            except Exception:
                raw.close()
                raise

        try:
            print(f'Starting isolated feature demo {project}', flush=True)
            compose('run', '--build', '--rm', '--no-deps', 'certs')
            compose('up', '--build', '-d', 'proxy', 'proxy-tls')
            for service in ('proxy', 'proxy-tls'):
                for backend in (1, 2, 3):
                    wait_log(service, f'backend=backend{backend}:349{backend} state=UP')
            ids = {service: compose('ps', '-q', service).strip() for service in ('proxy', 'proxy-tls')}
            for _ in range(3):
                s = tls_connect(certs/'localhost.crt')
                echo(s)
                s.unwrap().close()
            log = compose('logs', '--no-color', 'proxy-tls')
            choices = re.findall(r'assigned connection=\d+ backend=(\S+)', log)[-3:]
            assert len(set(choices)) == 1, choices
            result = subprocess.run([sys.executable, str(ROOT/'tests'/'client.py'), '--tls',
                                     '--port', str(tls_port), '--cafile', str(certs/'localhost.crt'),
                                     'CLI TLS verified'], capture_output=True, text=True, timeout=10)
            assert result.returncode == 0 and result.stdout.strip() == 'CLI TLS verified', result.stderr
            print('PASS: verified TLS echo and sticky reconnects through Docker', flush=True)

            original = (configs/'proxy.conf').read_text()
            valid = original.replace('algorithm=round-robin', 'algorithm=least-connections')
            with socket.create_connection(('127.0.0.1', plain_port), timeout=5) as existing:
                echo(existing)
                write('proxy.conf', valid+'\nblocked_ip=0.0.0.0/0\n')
                compose('kill', '-s', 'SIGHUP', 'proxy')
                wait_log('proxy', 'reload applied')
                echo(existing)
                with socket.create_connection(('127.0.0.1', plain_port), timeout=5) as blocked:
                    try:
                        assert blocked.recv(1) == b''
                    except ConnectionResetError:
                        pass
                write('proxy.conf', valid)
                compose('kill', '-s', 'SIGHUP', 'proxy')
                wait_log('proxy', 'reload applied', 2)
                write('proxy.conf', valid+'\nunknown_key=invalid\n')
                compose('kill', '-s', 'SIGHUP', 'proxy')
                wait_log('proxy', 'reload rejected:')
                with socket.create_connection(('127.0.0.1', plain_port), timeout=5) as new:
                    echo(new)
            print('PASS: reload preserves sessions, applies IP blocks and rejects invalid config', flush=True)

            original_tls = (configs/'proxy-tls.conf').read_text()
            limited = original_tls.replace('rate_per_second=20', 'rate_per_second=1').replace('rate_burst=40', 'rate_burst=1')
            write('proxy-tls.conf', limited)
            compose('kill', '-s', 'SIGHUP', 'proxy-tls')
            wait_log('proxy-tls', 'reload applied')
            old = tls_connect(certs/'localhost.crt')
            try:
                echo(old)
                try:
                    unexpected = tls_connect(certs/'localhost.crt')
                except (ssl.SSLError, ConnectionResetError):
                    pass
                else:
                    unexpected.close()
                    raise AssertionError('Rate limit did not reject second handshake')
                wait_log('proxy-tls', 'rejected reason=rate-limit')
                compose('run', '--rm', '--no-deps', 'certs', 'python3', 'tests/generate_certs.py', '--out', '/certs/rotated', '--owner-uid', '10001')
                rotated = original_tls.replace('../certs/localhost', '../certs/rotated/localhost').replace('rate_per_second=20', 'rate_per_second=0')
                write('proxy-tls.conf', rotated)
                compose('kill', '-s', 'SIGHUP', 'proxy-tls')
                wait_log('proxy-tls', 'reload applied', 2)
                new = tls_connect(certs/'rotated'/'localhost.crt')
                try:
                    assert old.getpeercert(binary_form=True) != new.getpeercert(binary_form=True)
                    echo(old)
                    echo(new)
                    new.unwrap().close()
                finally:
                    new.close()
                old.unwrap().close()
            finally:
                old.close()
            for service, container_id in ids.items():
                assert compose('ps', '-q', service).strip() == container_id
            print('PASS: rate limiting and certificate rotation without restarting either proxy', flush=True)
        except Exception:
            print(compose('logs', '--no-color', '--tail', '50'))
            raise
        finally:
            compose('down', '--remove-orphans')


if __name__ == '__main__':
    main()
