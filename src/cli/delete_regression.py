#!/usr/bin/env python3
"""Assert four raw CPU instances can be deleted promptly after sustained sampling."""
import argparse
import http.client
import json
import time
import urllib.parse


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', default='http://127.0.0.1:8090')
    parser.add_argument('--seconds', type=float, default=30)
    parser.add_argument('--instances', type=int, default=4)
    args = parser.parse_args()
    url = urllib.parse.urlsplit(args.url)

    def request(method, path, body=None):
        conn = http.client.HTTPConnection(url.hostname, url.port or 80, timeout=5)
        conn.request(method, '/api/v1/' + path,
                     json.dumps(body) if body is not None else None,
                     {'Content-Type': 'application/json'})
        response = conn.getresponse()
        value = json.loads(response.read())
        status = response.status
        conn.close()
        if status >= 400:
            raise RuntimeError((status, value))
        return status, value

    def operation(method, path, body=None):
        start = time.monotonic()
        status, value = request(method, path, body)
        assert status == 202, (status, value)
        deadline = start + 2
        while time.monotonic() < deadline:
            _, result = request('GET', 'operations/' + value['id'])
            if result['state'] in ('succeeded', 'failed', 'cancelled'):
                assert result['state'] == 'succeeded', result
                elapsed = time.monotonic() - start
                assert elapsed < 2, elapsed
                return result['id'], elapsed
            time.sleep(.005)
        raise TimeoutError(value)

    config = {'interval_ms': 100, 'per_cpu': True,
              'raw_per_cpu': True, 'proc_root': '/proc'}
    names = ['delete-repro-%d' % n for n in range(args.instances)]
    for name in names:
        operation('POST', 'instances', {'plugin_id': 'cpu_proc',
                                       'instance_id': name, 'config': config})
    _, start_health = request('GET', 'health')
    time.sleep(args.seconds)
    _, before = request('GET', 'instances')
    _, after_sampling = request('GET', 'health')
    steps = {i['id']: i['stats']['steps'] for i in before['instances'] if i['id'] in names}
    assert len(steps) == len(names) and min(steps.values()) >= 10, steps
    durations = {}
    for name in names:
        op_id, duration = operation('DELETE', 'instances/' + name)
        durations[name] = {'operation': op_id, 'seconds': duration}
    _, remaining = request('GET', 'instances')
    assert not any(i['id'] in names for i in remaining['instances']), remaining
    _, metrics = request('GET', 'metrics')
    assert not any(s['instance'] in names for s in metrics['series']), metrics
    _, final = request('GET', 'health')
    print(json.dumps({'instances': len(names), 'config': config,
                      'sampling_seconds': args.seconds, 'steps': steps,
                      'deletes': durations, 'pending_cleanups': final.get('pending_cleanups'),
                      'consumed_delta': after_sampling.get('consumed_batches', 0)-start_health.get('consumed_batches', 0),
                      'dropped_retired_batches': final.get('dropped_retired_batches'),
                      'remaining_instances': len(remaining['instances']),
                      'remaining_series': len(metrics['series'])}, indent=2))


if __name__ == '__main__':
    main()
