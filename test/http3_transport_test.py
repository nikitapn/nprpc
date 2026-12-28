#!/usr/bin/env python3
"""HTTP/3 requests from a client that is not ours (aioquic)."""
import asyncio
import hashlib
import os
import pathlib
import select
import ssl
import subprocess
import sys
import tempfile

try:
    from aioquic.asyncio.client import connect
    from aioquic.asyncio.protocol import QuicConnectionProtocol
    from aioquic.h3.connection import H3_ALPN, H3Connection
    from aioquic.h3.events import DataReceived, HeadersReceived
    from aioquic.quic.configuration import QuicConfiguration
except ImportError:
    print('http3_transport requires Python aioquic')
    sys.exit(77)

PORT = 28480
FILE_SIZE = 12_000_000
fixture, cert, key = sys.argv[1:4]


class Client(QuicConnectionProtocol):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.http = H3Connection(self._quic)
        self.pending = {}
        self.largest_datagram = 0

    def datagram_received(self, data, addr):
        self.largest_datagram = max(self.largest_datagram, len(data))
        super().datagram_received(data, addr)

    def quic_event_received(self, event):
        for h3 in self.http.handle_event(event):
            if not isinstance(h3, (HeadersReceived, DataReceived)):
                continue
            request = self.pending[h3.stream_id]
            if isinstance(h3, HeadersReceived):
                request['status'] = int(dict(h3.headers)[b':status'])
            else:
                request['body'] += h3.data
            if h3.stream_ended:
                request['done'].set_result(None)

    async def get(self, path):
        stream = self._quic.get_next_available_stream_id()
        request = self.pending[stream] = {
            'body': bytearray(), 'done': asyncio.get_running_loop().create_future()}
        self.http.send_headers(stream, [
            (b':method', b'GET'), (b':scheme', b'https'),
            (b':authority', f'localhost:{PORT}'.encode()), (b':path', path.encode())],
            end_stream=True)
        self.transmit()
        await asyncio.wait_for(request['done'], 20)
        return request['status'], bytes(request['body'])


def client(host='127.0.0.1'):
    configuration = QuicConfiguration(is_client=True, alpn_protocols=H3_ALPN,
                                      server_name='localhost',
                                      max_data=64 << 20, max_stream_data=32 << 20)
    configuration.verify_mode = ssl.CERT_NONE
    return connect(host, PORT, configuration=configuration, create_protocol=Client)


def expect(label, ok, detail=''):
    if not ok:
        raise AssertionError(f'{label} {detail}')
    print('PASS:', label, flush=True)


async def run(expected):
    async with client() as c:
        status, body = await c.get('/hello.txt')
        expect('a small file', (status, body) == (200, b'hello'), (status, body))
        status, _ = await c.get('/missing')
        expect('a missing file is 404', status == 404, status)

        status, body = await c.get('/payload')
        expect('a large file arrives whole',
               status == 200 and hashlib.sha256(body).digest() == expected, (status, len(body)))
        # Without UDP segmentation in the kernel the server has to split its
        # bursts itself; one sent whole would be tens of kilobytes.
        expect('packets fit the path', c.largest_datagram <= 1500, c.largest_datagram)

        replies = await asyncio.gather(*(c.get('/hello.txt') for _ in range(50)))
        expect('50 requests at once', all(r == (200, b'hello') for r in replies))

    async def one():
        async with client() as c:
            return await c.get('/hello.txt')
    replies = await asyncio.gather(*(one() for _ in range(20)))
    expect('20 connections at once', all(r == (200, b'hello') for r in replies))


with tempfile.TemporaryDirectory(prefix='nprpc-http3-') as directory:
    www = pathlib.Path(directory)
    payload = os.urandom(FILE_SIZE)
    (www / 'payload').write_bytes(payload)
    (www / 'hello.txt').write_bytes(b'hello')
    server = subprocess.Popen([fixture, cert, key, str(www), str(PORT)],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    try:
        if not select.select([server.stdout], [], [], 10)[0] or server.stdout.readline().strip() != 'ready':
            raise AssertionError('server did not start')
        asyncio.run(run(hashlib.sha256(payload).digest()))
        if server.poll() is not None:
            raise AssertionError('server exited')
    finally:
        server.kill()
        server.wait()
