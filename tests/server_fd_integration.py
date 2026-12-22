"""Keep ingress working above FD_SETSIZE and measure steady-state socket use."""
import json
import os
import resource
import sys
import tempfile
import threading
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from server_admission_integration import until
from server_integration import request
from server_memory_budget_integration import server, submit, status


class Backend(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *_):
        pass

    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        self.server.peers.add(self.client_address)
        self.send_response(200)
        self.send_header('Content-Length', '13')
        self.end_headers()
        self.wfile.write(b'{"text":"ok"}')


def sockets(pid):
    count = 0
    for fd in Path(f'/proc/{pid}/fd').iterdir():
        try:
            count += os.readlink(fd).startswith('socket:')
        except FileNotFoundError:
            pass
    return count


def run(binary):
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < 2048:
        resource.setrlimit(resource.RLIMIT_NOFILE, (2048, hard))
    with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
        root = Path(folder)
        image = root / 'test.ppm'
        image.write_bytes(b'P6\n16 16\n255\n' + b'x' * 768)
        # Fill the low range without opening hundreds of actual TCP sessions.
        keep = [stack.enter_context(open(os.devnull, 'rb')).fileno() for _ in range(1100)]
        backend = stack.enter_context(ThreadingHTTPServer(('127.0.0.1', 0), Backend))
        backend.peers = set()
        thread = threading.Thread(target=backend.serve_forever, daemon=True)
        thread.start()
        stack.callback(thread.join)
        stack.callback(backend.shutdown)
        config = {
            'version': 1,
            'layout': {'provider': 'normalized', 'model': 'layout'},
            'models': {
                'layout': {'backend': 'mock', 'response': {'boxes': [
                    {'type': 'text', 'bbox': [0, 0, 1, 1]}]}},
                'ocr': {'backend': 'http_json', 'instances': 1, 'max_concurrent_requests': 128,
                        'endpoint': f'http://127.0.0.1:{backend.server_port}/ocr',
                        'inference_aimd': {'enabled': True, 'initial_concurrency': 1}}},
            'routes': {'text': {'model': 'ocr'}},
            'server': {'fair_pages': True, 'stream_results': True}}
        with server(binary, root, config, with_pid=True, pass_fds=keep) as (base, pid):
            initial = sockets(pid)
            for i in range(512):
                job = submit(base, image)
                until(lambda: status(base, job)['status'] in ('succeeded', 'failed'))
                assert status(base, job)['status'] == 'succeeded'
                assert request(base, f'/v1/jobs/{job}/result')[0] == 200
                if i % 64 == 0:
                    assert request(base, '/healthz')[0] == 200
            until(lambda: sockets(pid) <= initial + 5)
            m = request(base, '/v1/metrics')[1]
            http = m['http']
            print('FD regression:', http, 'sockets:', initial, sockets(pid), 'peers:', len(backend.peers))
            assert m['succeeded_total'] == 512 and len(backend.peers) == 1
            assert http['peak_accepted_fd'] >= 1024 and http['closed_total'] >= 512
            assert http['connections_active'] <= 5


if __name__ == '__main__':
    run(sys.argv[1])
