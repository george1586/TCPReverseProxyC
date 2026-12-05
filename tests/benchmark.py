"""Reproducible, closed-loop TCP benchmark; starts and cleans up its own servers.

Reports request RTT separately from connection/TLS setup latency. Performance
depends on the shared load-generator machine; this is not a saturation claim.
"""
import argparse
import concurrent.futures
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import socket
import ssl
import statistics
import subprocess
import tempfile
import time

from integration import Processes, ROOT, ports, receive
from generate_certs import generate


def percentile(values, fraction):
    ordered = sorted(values)
    return ordered[min(len(ordered)-1, int((len(ordered)-1)*fraction))] if ordered else None


def run_load(port, args, context=None):
    payload = bytes(range(256)) * (args.payload_bytes//256) + bytes(range(args.payload_bytes % 256))

    def session(_):
        timings = []
        setup = None
        try:
            start = time.perf_counter()
            s = socket.create_connection(('127.0.0.1', port), timeout=10)
            try:
                if context:
                    s = context.wrap_socket(s, server_hostname='localhost')
                setup = (time.perf_counter()-start)*1000
                for _ in range(args.requests_per_connection):
                    begin = time.perf_counter()
                    s.sendall(payload)
                    if receive(s, len(payload)) != payload:
                        raise ValueError('data mismatch')
                    timings.append((time.perf_counter()-begin)*1000)
                if context:
                    s.unwrap().close()
                else:
                    s.shutdown(socket.SHUT_WR)
                    if s.recv(1) != b'':
                        raise ValueError('unexpected trailing data')
            finally:
                s.close()
            return timings, setup, None
        except Exception as error:
            return timings, setup, f'{type(error).__name__}: {error}'

    # Warm-up is excluded from measured results and fails loudly.
    _, _, error = session(0)
    if error:
        raise RuntimeError('Warm-up failed: '+error)
    begin = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.concurrency) as pool:
        sessions = list(pool.map(session, range(args.connections)))
    elapsed = time.perf_counter()-begin
    timings = [value for values, _, _ in sessions for value in values]
    setup = [value for _, value, _ in sessions if value is not None]
    errors = [error for _, _, error in sessions if error]
    return dict(elapsed_seconds=elapsed, successful_requests=len(timings),
                expected_requests=args.connections*args.requests_per_connection,
                incomplete_requests=args.connections*args.requests_per_connection-len(timings),
                failed_connections=len(errors), error_examples=sorted(set(errors))[:5],
                requests_per_second=len(timings)/elapsed,
                payload_mib_per_second=len(timings)*args.payload_bytes/(1024**2)/elapsed,
                rtt_ms={f'p{p}': percentile(timings, p/100) for p in (50, 95, 99)},
                connection_setup_ms={f'p{p}': percentile(setup, p/100) for p in (50, 95, 99)})


def command(*args):
    try:
        result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=10)
        return result.stdout.strip() if result.returncode == 0 else 'unavailable'
    except (OSError, subprocess.TimeoutExpired):
        return 'unavailable'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--connections', type=int, default=240)
    parser.add_argument('--concurrency', type=int, default=24)
    parser.add_argument('--requests-per-connection', type=int, default=10)
    parser.add_argument('--payload-bytes', type=int, default=4096)
    parser.add_argument('--repetitions', type=int, default=3)
    parser.add_argument('--output', type=Path, default=ROOT/'benchmarks'/'latest.json')
    args = parser.parse_args()
    if not (1 <= args.concurrency <= 80 and args.connections >= args.concurrency and
            1 <= args.requests_per_connection <= 10000 and 1 <= args.payload_bytes <= 65536 and 1 <= args.repetitions <= 20):
        parser.error('Invalid workload: concurrency 1..80, connections >= concurrency, requests 1..10000, bytes 1..65536, repetitions 1..20')
    binaries = {name: hashlib.sha256((ROOT/name).read_bytes()).hexdigest() for name in ('revproxy', 'server1')}
    cpu = 'unavailable'
    if Path('/proc/cpuinfo').exists():
        cpu = next((line.split(':', 1)[1].strip() for line in Path('/proc/cpuinfo').read_text().splitlines() if line.startswith('model name')), cpu)
    report = dict(timestamp_utc=datetime.now(timezone.utc).isoformat(),
                  environment=dict(platform=platform.platform(), python=platform.python_version(),
                                   openssl=ssl.OPENSSL_VERSION, cpu=cpu, cpu_count=os.cpu_count(),
                                   compiler=((ROOT/'build-info.txt').read_text() if (ROOT/'build-info.txt').exists() else command('g++', '--version')).split('\n')[0],
                                   git_head=command('git', 'rev-parse', 'HEAD'), binary_sha256=binaries,
                                   note='Load generator, proxy and backends share this machine/container; no CPU pinning.'),
                  workload={key: value for key, value in vars(args).items() if key != 'output'}, variants=[])
    with tempfile.TemporaryDirectory() as tmp:
        cert, key = generate(tmp)
        context = ssl.create_default_context(cafile=str(cert))
        processes = Processes()
        try:
            with ports(4) as assigned:
                proxy_port, *backend_ports = assigned
            for i, p in enumerate(backend_ports, 1):
                processes.start(f'server{i}', p)
            for variant in ('direct', 'round-robin', 'least-connections', 'tls-round-robin', 'tls-least-connections'):
                proxy = None
                target = backend_ports[0]
                use_tls = variant.startswith('tls-')
                if variant != 'direct':
                    target = proxy_port
                    settings = [f'listen_port={target}', 'listen_host=127.0.0.1',
                                'algorithm='+variant.removeprefix('tls-'),
                                'sticky_seconds=0', 'rate_per_second=0']
                    settings += [f'backend=127.0.0.1:{p}' for p in backend_ports]
                    if use_tls:
                        settings += [f'tls_cert={cert}', f'tls_key={key}']
                    config = Path(tmp)/'bench.conf'
                    config.write_text('\n'.join(settings)+'\n')
                    proxy = processes.start('revproxy', '--config', config)
                runs = [run_load(target, args, context if use_tls else None) for _ in range(args.repetitions)]
                report['variants'].append(dict(name=variant, runs=runs))
                print(f'{variant}: median {statistics.median(r["requests_per_second"] for r in runs):.1f} req/s, errors {sum(r["failed_connections"] for r in runs)}', flush=True)
                if proxy:
                    proxy.terminate()
                    proxy.wait(timeout=5)
        finally:
            processes.close()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2)+'\n')
    lines = ['# Measured TCP benchmark', '', f'UTC: {report["timestamp_utc"]}', '',
             f'Environment: {report["environment"]["platform"]}; {cpu}; {os.cpu_count()} visible CPUs.',
             f'Python {platform.python_version()}; {ssl.OPENSSL_VERSION}.', '',
             f'Each run: {args.connections} connections, concurrency {args.concurrency}, {args.requests_per_connection} requests/connection, {args.payload_bytes} bytes/request. {args.repetitions} repetitions.', '',
             'Each table value is the median across runs; latency columns are medians of per-run percentiles.',
             'RTT excludes setup; setup includes the TLS handshake where applicable. MiB/s counts request payload once (echo sends it in both directions).', '',
             '| Variant | Requests/s | Payload MiB/s | RTT p50 ms | RTT p95 ms | RTT p99 ms | Setup p95 ms | Failed connections |',
             '|---|---:|---:|---:|---:|---:|---:|---:|']
    for variant in report['variants']:
        runs = variant['runs']
        values = [statistics.median(r[key] for r in runs) for key in ('requests_per_second', 'payload_mib_per_second')]
        values += [statistics.median(r['rtt_ms'][p] for r in runs) for p in ('p50', 'p95', 'p99')]
        values += [statistics.median(r['connection_setup_ms']['p95'] for r in runs)]
        lines.append('| '+variant['name']+' | '+' | '.join(f'{v:.3f}' for v in values)+f' | {sum(r["failed_connections"] for r in runs)} |')
    lines += ['', 'Raw results, per-run durations, successful request counts, errors and executable SHA-256 hashes are in the adjacent JSON file.',
              'Sticky and rate limiting are disabled for comparability. Both backends and the load generator run locally; results are a reproducible example, not a production capacity guarantee.',
              'No synthetic latency values or retries that hide errors are used. Compare algorithms with the workload in mind: equal echo servers do not demonstrate the advantage of least-connections under uneven session lifetimes.', '']
    args.output.with_suffix('.md').write_text('\n'.join(lines))
    if any(r['failed_connections'] for v in report['variants'] for r in v['runs']):
        raise SystemExit('Benchmark completed with errors; see JSON')


if __name__ == '__main__':
    main()
