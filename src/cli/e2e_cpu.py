#!/usr/bin/env python3
"""Verify cpu_proc REST lifecycle against a fresh service; WS uses loadgen.py."""
import argparse
import http.client
import json
import time
import urllib.parse


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', default='http://127.0.0.1:8090')
    args = parser.parse_args()
    url = urllib.parse.urlsplit(args.url)

    def request(method, path, body=None, headers=None):
        connection = http.client.HTTPConnection(url.hostname, url.port or 80, timeout=10)
        connection.request(method, '/api/v1/' + path,
                           json.dumps(body) if body is not None else None,
                           headers or {'Content-Type': 'application/json'})
        response = connection.getresponse()
        result = json.loads(response.read())
        status, head = response.status, dict(response.getheaders())
        connection.close()
        return status, result, head

    def operation(method, path, body=None, headers=None):
        status, result, _ = request(method, path, body, headers)
        assert status == 202, (status, result)
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            _, op, _ = request('GET', 'operations/' + result['id'])
            if op['state'] in ('succeeded', 'failed'):
                assert op['state'] == 'succeeded', op
                return op
            time.sleep(.005)
        raise TimeoutError(result)

    _, before, _ = request('GET', 'features/cpu_proc')
    assert before['state'] == 'disabled', before
    revision = before['revision'] + 1
    operation('POST', 'features/cpu_proc:enable', {'config': {'per_cpu': False}})
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        _, metrics, _ = request('GET', 'metrics?metric=system.load1')
        if metrics['series'] and len(metrics['series'][0]['points']) >= 3:
            break
        time.sleep(.05)
    assert len(metrics['series'][0]['points']) >= 3, metrics
    assert metrics['series'][0]['points'][0]['t'] > 10**18, metrics
    status, _, head = request('POST', 'features/cpu_proc:enable', {})
    assert status == 200 and 'Location' not in head, (status, head)
    body = {'config': {'interval_ms': 500, 'per_cpu': False,
                       'raw_per_cpu': False, 'proc_root': '/proc'}, 'revision': revision}
    headers = {'Content-Type': 'application/json', 'If-Match': '"rev-%d"' % revision}
    operation('PATCH', 'features/cpu_proc', body, headers)
    _, feature, _ = request('GET', 'features/cpu_proc')
    assert feature['revision'] == revision + 1 and feature['state'] == 'enabled', feature
    status, _, _ = request('PATCH', 'features/cpu_proc', body, headers)
    assert status == 412, status
    operation('POST', 'features/cpu_proc:disable', {})
    _, disabled, _ = request('GET', 'features/cpu_proc')
    _, instances, _ = request('GET', 'instances')
    _, history, _ = request('GET', 'metrics')
    assert disabled['state'] == 'disabled' and instances['instances'] == [] and history['series'] == []
    print(json.dumps({'real_cpu_points': len(metrics['series'][0]['points']), 'epoch_ns': True,
                      'enable_noop': 200, 'patch_applied_revision': feature['revision'],
                      'stale_patch': status, 'disabled_state': disabled['state'],
                      'remaining_instances': 0, 'remaining_series': 0}))


if __name__ == '__main__':
    main()
