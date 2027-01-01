#!/usr/bin/env python3
"""HTTP/3 downloads whose client changes network, and so its connection ID.

The router has never seen the new ID: it was issued inside encrypted frames.
Only the server ID in it tells which backend it belongs to.
"""
import json
import os
import pathlib
import re
import select
import socket
import subprocess
import sys
import tempfile
import time

FILE_SIZE = 12_000_000
MIGRATE_AFTER = 4_000_000
SERVER_PORT, FIRST_PORT, SECOND_PORT = 28490, 28491, 28492
ROUTER_TCP_PORT, ROUTER_PORT = 28493, 28494

fixture, router, cert, key, client = sys.argv[1:6]


def expect(label, ok, detail=''):
    if not ok:
        raise AssertionError(f'{label}\n{detail}')
    print('PASS:', label, flush=True)


with tempfile.TemporaryDirectory(prefix='nprpc-http3-migration-') as directory:
    root = pathlib.Path(directory)
    www = root / 'www'
    www.mkdir()
    payload = os.urandom(FILE_SIZE)
    (www / 'payload').write_bytes(payload)

    egress = f'migration_{os.getpid()}_s'
    decoy = f'migration_{os.getpid()}_a'
    ingress = f'migration_{os.getpid()}_b'
    (root / 'router.json').write_text(json.dumps({
        'listen_address': '127.0.0.1', 'listen_tcp_port': ROUTER_TCP_PORT, 'listen_udp_port': ROUTER_PORT,
        'http_redirect_port': 0, 'acme_webroot': '', 'default_tcp_backend': '', 'default_udp_backend': '',
        'udp_session_timeout_sec': 120, 'shm_egress_channel': egress, 'num_workers': 1, 'stats_interval_sec': 1,
        # The client's backend is the second, so taking any SHM route won't do.
        'routes': [{'sni': 'decoy', 'udp_backend': f'127.0.0.1:{FIRST_PORT}', 'shm_ingress_channel': decoy},
                   {'sni': 'localhost', 'udp_backend': f'127.0.0.1:{SECOND_PORT}', 'shm_ingress_channel': ingress}],
    }))
    router_log = root / 'router.log'

    def start_server(*args):
        server = subprocess.Popen([fixture, cert, key, str(www), *args],
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        processes.append(server)
        if not select.select([server.stdout], [], [], 10)[0] or server.stdout.readline().strip() != 'ready':
            raise AssertionError('server did not start')

    def download(label, port):
        """Returns the connection IDs the client sent to before and after it moved."""
        out = root / 'downloaded'
        out.unlink(missing_ok=True)
        result = subprocess.run([client, str(port), '/payload', str(out), str(MIGRATE_AFTER)],
                                capture_output=True, text=True, timeout=30)
        expect(label, result.returncode == 0 and out.read_bytes() == payload, result.stderr)
        return [bytes.fromhex(cid) for cid in result.stdout.split()]

    def stats():
        """The next [stats] line, which covers all that came before."""
        seen = router_log.read_text().count('[stats]')
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            lines = [l for l in router_log.read_text().splitlines() if l.startswith('[stats]')]
            if len(lines) > seen:
                return {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)(?: |$)', lines[-1])} | {'raw': lines[-1]}
            time.sleep(0.05)
        raise AssertionError('no [stats] line')

    processes = []
    try:
        processes.append(subprocess.Popen([router, str(root / 'router.json')],
                                          stdout=subprocess.DEVNULL, stderr=router_log.open('w')))
        time.sleep(0.5)
        start_server(str(SERVER_PORT))
        start_server(str(FIRST_PORT), egress, decoy)
        start_server(str(SECOND_PORT), egress, ingress)
        time.sleep(0.5)

        download('direct, a fresh connection ID from a new address', SERVER_PORT)
        before, after = download('through the router, a fresh connection ID from a new address', ROUTER_PORT)
        expect('both IDs name the same server', before[1:5] == after[1:5], (before.hex(), after.hex()))
        expect('the rest of the IDs differ', before[5:] != after[5:], (before.hex(), after.hex()))
        s = stats()
        expect('the move is counted', s['server_id_routed'] == 1 and s['moved_clients'] == 1, s['raw'])

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.sendto(b'\x40\x00' + bytes(b ^ 0xff for b in after[1:5]) + os.urandom(60), ('127.0.0.1', ROUTER_PORT))
        sock.close()
        s = stats()
        expect('an unknown server ID is dropped',
               s['unknown_short_header'] == 1 and s['server_id_routed'] == 1, s['raw'])
    finally:
        for process in processes:
            process.kill()
            process.wait()
        for channel, suffix in ((egress, 's2c'), (decoy, 'c2s'), (ingress, 'c2s')):
            pathlib.Path(f'/dev/shm/nprpc_{channel}_{suffix}').unlink(missing_ok=True)
