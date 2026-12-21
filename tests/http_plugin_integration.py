"""Exercise the standalone example over real HTTP, CLI and REST."""
import base64
import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from model_pipelines_integration import read_result
from server_integration import finished, request
from server_memory_budget_integration import server, submit


class Vendor(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def do_POST(self):
        items = json.loads(self.rfile.read(int(self.headers['Content-Length'])))['instances']
        assert self.headers['X-Tenant'] == 'demo'
        assert self.headers['Authorization'] == 'Bearer test-only'
        assert all(base64.b64decode(v['png']).startswith(b'\x89PNG') for v in items)
        self.server.calls.append((self.path, len(items), self.client_address))
        results = [{'markdown': 'read:' + v['instruction']} for v in items]
        for item in items:
            score = {'text': 0.0, 'title': 0.875}.get(item['instruction'])
            if score is None:
                assert 'detector_score' not in item
            else:
                assert item['detector_score'] == score
        response = {'predictions': results}
        if self.path == '/short':
            response['finish_reason'] = 'length'
        if self.server.usage:
            response['usage'] = {'total_tokens': 37, 'completion_tokens': 12}
        body = json.dumps(response).encode()
        self.send_response(429 if self.path == '/busy' else 200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def run(cli, rest, root, http):
    repo = Path(__file__).resolve().parents[1]
    example = repo/'examples/http-plugin'
    subprocess.run(['c++', '-std=c++17', '-shared', '-fPIC', '-I', repo/'include',
                    example/'vendor.cpp', '-o', root/'vendor.so'], check=True)
    config = json.loads((example/'config.json').read_text())
    image = root/'test.ppm'
    image.write_bytes(b'P6\n20 10\n255\n' + b'\xff'*600)
    cfg = root/'config.json'
    endpoint = f'http://127.0.0.1:{http.server_port}'
    os.environ['EXAMPLE_KEY'] = 'test-only'
    model = config['executors']['service']
    model.update(endpoint=endpoint+'/single', api_key_env='EXAMPLE_KEY', max_concurrent_requests=1)

    def invoke(name, error=None):
        cfg.write_text(json.dumps(config))
        result = subprocess.run([cli, '--config', cfg, '--input', image, '--output', root/name],
                                capture_output=True, timeout=15)
        if error:
            assert result.returncode and error in result.stderr, result
        else:
            assert not result.returncode, result.stderr
            return json.loads((root/name/'result.json').read_text())['pages'][0]['blocks']

    assert invoke('single')[0]['text'] == 'read:Read the page.'
    model['plugin_options']['tenant'] = 'bad\r\nX-Extra: header'
    invoke('injection', b'invalid HTTP plugin header')
    assert len(http.calls) == 1
    model['plugin_options']['tenant'] = 'demo'
    model['request_plugin'] = 'unknown'
    invoke('unknown', b'unknown HTTP request plugin')
    model['request_plugin'] = 'vendor.ocr'
    model['endpoint'] = endpoint+'/busy'
    invoke('busy', b'HTTP status 429')
    model['endpoint'] = endpoint+'/short'
    invoke('short', b'output truncated')
    model['endpoint'] = endpoint+'/single'
    config['plugins'][0]['library'] = str(root/'vendor.so')
    with server(rest, root, config) as url:
        for usage in (True, False):
            http.usage = usage
            job = submit(url, image)
            assert finished(url, job)['status'] == 'succeeded'
            assert read_result(url, job)[0]['text'] == 'read:Read the page.'
        assert http.calls[-1] == http.calls[-2], 'connection was not reused'

        stats = request(url, '/v1/metrics')[1]['models']['service']
        assert stats['usage_samples_total'] == 1, stats
        assert stats['actual_prompt_tokens_total'] == 25 and stats['actual_completion_tokens_total'] == 12
    http.usage = True
    config = {'version': 1, 'execution': {'workers': 2, 'box_workers': 2}, 'plugins': config['plugins'],
              'layout': {'provider': 'normalized', 'model': 'layout', 'coordinates': 'normalized'},
              'models': {'layout': {'backend': 'mock', 'response': {'boxes': [
                  {'type': 'text', 'score': 0, 'bbox': [0,0,1,.5]},
                  {'type': 'title', 'score': .875, 'bbox': [0,.5,1,1]}]}},
                         'ocr': model},
              'routes': {k: {'model': 'ocr', 'prompt': k} for k in ('text', 'title')}}
    assert [b['text'] for b in invoke('boxes')] == ['read:text', 'read:title']
    model.update(batch_size=2, batch_endpoint=endpoint+'/batch', max_batch_wait_ms=300)
    config['execution']['async_recognition'] = {'enabled': True, 'workers': 2}
    assert [b['text'] for b in invoke('batch')] == ['read:text', 'read:title']
    assert http.calls[-1][:2] == ('/batch', 2)
    with server(rest, root, config) as url:
        job = submit(url, image)
        assert finished(url, job)['status'] == 'succeeded'
        stats = request(url, '/v1/metrics')[1]['models']['ocr']
        assert stats['usage_samples_total'] == 1 and stats['actual_completion_tokens_total'] == 12, stats
    print('PASS: HTTP plugin single/batch, headers, validation, status errors and REST keepalive')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as folder, ThreadingHTTPServer(('127.0.0.1', 0), Vendor) as http:
        http.calls = []
        http.usage = True
        threading.Thread(target=http.serve_forever, daemon=True).start()
        try:
            run(*sys.argv[1:], Path(folder), http)
        finally:
            http.shutdown()
