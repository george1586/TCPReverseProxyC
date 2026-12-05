"""Small binary-safe echo client, usable from PowerShell or Ubuntu."""
import argparse
import socket
import ssl

parser = argparse.ArgumentParser(description='Send a message through the TCP proxy')
parser.add_argument('message', nargs='?', default='Salut din client!')
parser.add_argument('--host', default='127.0.0.1')
parser.add_argument('--port', type=int, default=3490)
parser.add_argument('--tls', action='store_true')
parser.add_argument('--cafile', help='Trusted demo/server CA certificate')
parser.add_argument('--server-name', default='localhost')
args = parser.parse_args()
payload = args.message.encode('utf-8')
with socket.create_connection((args.host, args.port), timeout=5) as raw:
    connection = ssl.create_default_context(cafile=args.cafile).wrap_socket(raw, server_hostname=args.server_name) if args.tls else raw
    connection.sendall(payload)
    echoed = bytearray()
    # TLS clients read the expected response before sending close_notify.
    if not args.tls:
        connection.shutdown(socket.SHUT_WR)
    while not args.tls or len(echoed) < len(payload):
        block = connection.recv(max(1, min(65536, len(payload)-len(echoed))) if args.tls else 65536)
        if not block:
            break
        echoed.extend(block)
    if args.tls:
        connection.unwrap().close()
if echoed != payload:
    raise SystemExit('ERROR: received data differs from the sent message')
print(echoed.decode('utf-8'))
