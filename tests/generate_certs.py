"""Generate a short-lived, self-signed localhost DEMO certificate with OpenSSL."""
import argparse
import os
from pathlib import Path
import subprocess


def generate(folder, name='localhost'):
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    cert, key = folder / (name + '.crt'), folder / (name + '.key')
    if cert.exists() or key.exists():
        raise FileExistsError('Certificate/key already exists; choose a fresh directory/name')
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                    '-keyout', str(key), '-out', str(cert), '-days', '7',
                    '-subj', '/CN=localhost', '-addext', 'subjectAltName=DNS:localhost,IP:127.0.0.1'],
                   check=True, capture_output=True)
    key.chmod(0o600)
    return cert.resolve(), key.resolve()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', default='certs')
    parser.add_argument('--owner-uid', type=int, help='Linux owner for the private key (Docker tools service)')
    args = parser.parse_args()
    cert, key = generate(args.out)
    if args.owner_uid is not None:
        os.chown(key, args.owner_uid, args.owner_uid)
    print(f'Demo certificate: {cert}\nDemo key: {key}')
