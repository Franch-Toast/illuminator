#!/usr/bin/env python3
"""Short external REST/WS load probe; does not claim a soak or benchmark run."""
import argparse
import base64
import hashlib
import http.client
import json
import os
import socket
import struct
import threading
import time
import urllib.parse


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--url', default='http://127.0.0.1:8090')
    parser.add_argument('--plugin', default='fixture')
    parser.add_argument('--config', default='"sample"')
    parser.add_argument('--instances', type=int, default=100)
    parser.add_argument('--clients', type=int, default=50)
    parser.add_argument('--seconds', type=int, default=5)
    parser.add_argument('--pid', type=int)
    args = parser.parse_args()
    url = urllib.parse.urlsplit(args.url)
    host, port = url.hostname, url.port or 80

    def request(method, path, body=None):
        conn = http.client.HTTPConnection(host, port, timeout=15)
        conn.request(method, '/api/v1/' + path, json.dumps(body) if body is not None else None,
                     {'Content-Type': 'application/json'})
        res = conn.getresponse()
        result = json.loads(res.read())
        conn.close()
        if res.status >= 400:
            raise RuntimeError((res.status, result))
        if res.status == 202:
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                op = request('GET', 'operations/' + result['id'])
                if op['state'] == 'succeeded':
                    break
                if op['state'] in ('failed', 'cancelled'):
                    raise RuntimeError(op)
                time.sleep(.01)
            else:
                raise TimeoutError(result)
        return result

    def read_exact(sock, size):
        out = b''
        while len(out) < size:
            part = sock.recv(size-len(out))
            if not part:
                raise EOFError('WebSocket closed')
            out += part
        return out

    def receive(sock):
        head = read_exact(sock, 2)
        op, size = head[0] & 15, head[1] & 127
        if size == 126:
            size = struct.unpack('!H', read_exact(sock, 2))[0]
        elif size == 127:
            size = struct.unpack('!Q', read_exact(sock, 8))[0]
        if size > 8*1024*1024:
            raise ValueError('oversize WebSocket frame')
        return op, read_exact(sock, size)

    def send(sock, payload, opcode=2):
        size = len(payload)
        header = bytes([128 | opcode, 128 | (size if size < 126 else 126)])
        if size >= 126:
            header += struct.pack('!H', size)
        mask = os.urandom(4)
        sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def frame(kind, seq, payload):
        return struct.pack('<HBBIII', 0x4c49, 2, kind, seq, len(payload), 0) + payload

    def cpu_time(pid):
        with open('/proc/%d/stat' % pid) as f:
            fields = f.read().rsplit(')', 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')

    errors, counts = [], []
    stop = threading.Event()
    ids = ['load-%d' % n for n in range(args.instances)]
    threads = []
    try:
        for ident in ids:
            request('POST', 'instances', {'plugin_id': args.plugin, 'instance_id': ident,
                                         'config': json.loads(args.config)})
        instances = request('GET', 'instances')['instances']
        streams = [i['stream_id'] for i in instances if i['id'] in ids]
        start_health = request('GET', 'health')

        def client():
            sock = None
            try:
                sock = socket.create_connection((host, port), timeout=5)
                key = base64.b64encode(os.urandom(16)).decode()
                sock.sendall(('GET /api/v1/stream HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: %s\r\n\r\n' % (host, key)).encode())
                response = b''
                while not response.endswith(b'\r\n\r\n'):
                    response += read_exact(sock, 1)
                expected = base64.b64encode(hashlib.sha1((key+'258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest())
                if not response.startswith(b'HTTP/1.1 101') or expected not in response:
                    raise ValueError('invalid upgrade')
                seq, previous, data_frames = 0, 0, 0
                payload = struct.pack('<I', len(streams)) + b''.join(struct.pack('<I', s) for s in streams) + struct.pack('<IIIQ', 0, 1000, 2000, 0)
                while not stop.is_set():
                    op, packet = receive(sock)
                    if op == 9:
                        send(sock, packet, 10)
                        continue
                    if op == 8:
                        break
                    if op != 2 or len(packet) < 16:
                        raise ValueError('invalid frame')
                    magic, version, kind, server_seq, length, flags = struct.unpack_from('<HBBIII', packet)
                    if magic != 0x4c49 or version != 2 or length != len(packet)-16 or server_seq <= previous:
                        raise ValueError('invalid v2 header/sequence')
                    previous = server_seq
                    if kind == 2 and flags == 0 and struct.unpack_from('<I', packet, 16)[0] == 0:
                        seq += 1
                        send(sock, frame(7, seq, payload))
                    elif kind == 5:
                        seq += 1
                        send(sock, frame(6, seq, packet[16:]))
                    elif kind == 3:
                        data_frames += 1
                counts.append(data_frames)
            except (TimeoutError, OSError, EOFError) as exc:
                if not stop.is_set():
                    errors.append(str(exc))
            except Exception as exc:
                errors.append(str(exc))
            finally:
                if sock:
                    sock.close()

        for _ in range(args.clients):
            thread = threading.Thread(target=client)
            thread.start()
            threads.append(thread)
        start_cpu = cpu_time(args.pid) if args.pid else 0
        start = time.monotonic()
        time.sleep(args.seconds)
        end_health = request('GET', 'health')
        cpu_cores = (cpu_time(args.pid)-start_cpu)/(time.monotonic()-start) if args.pid else None
        rss = None
        if args.pid:
            with open('/proc/%d/status' % args.pid) as f:
                for line in f:
                    if line.startswith('VmRSS:'):
                        rss = int(line.split()[1])*1024
        stop.set()
        for thread in threads:
            thread.join(timeout=6)
        report = {'instances': len(streams), 'clients': args.clients, 'seconds': args.seconds,
                  'data_frames': sum(counts), 'clients_with_data': sum(c > 0 for c in counts),
                  'cpu_cores': cpu_cores, 'rss_bytes': rss, 'errors': errors,
                  'drops': {k: end_health.get(k, 0)-start_health.get(k, 0) for k in end_health if k.startswith('dropped_')}}
        print(json.dumps(report, indent=2))
        return int(bool(errors) or report['clients_with_data'] != args.clients)
    finally:
        stop.set()
        for ident in ids:
            try:
                request('DELETE', 'instances/' + ident)
            except Exception as exc:
                print('cleanup: %s: %s' % (ident, exc))


if __name__ == '__main__':
    raise SystemExit(main())
