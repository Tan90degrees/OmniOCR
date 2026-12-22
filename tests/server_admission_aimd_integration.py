"""Verify adaptive entry gating without changing in-flight extraction."""
import concurrent.futures
import json
import threading
import time
from http.server import ThreadingHTTPServer
from pathlib import Path
import sys
import tempfile
from server_admission_integration import until
from server_integration import OCRHandler, finished, request
from server_memory_budget_integration import server, submit


def run(binary):
    with tempfile.TemporaryDirectory() as dirname:
        root = Path(dirname)
        raster = root / 'small.ppm'
        raster.write_bytes(b'P6\n1 1\n255\n\x80\x80\x80')
        cgroup = root / 'fake-cgroup'
        cgroup.mkdir()
        (cgroup / 'memory.max').write_text('100')
        current = cgroup / 'memory.current'
        current.write_text('40')
        config = {
            'version': 1,
            'layout': {'provider': 'normalized', 'model': 'layout'},
            'models': {
                'layout': {'backend': 'mock', 'response': {'boxes': [{'type': 'text', 'bbox': [0, 0, 1, 1]}]}},
                'ocr': {'backend': 'mock', 'response': {'text': 'ok'}}},
            'routes': {'text': {'model': 'ocr'}},
            'server': {'max_active_jobs': 8, 'memory_budget': {'enabled': True},
                       'resource_admission': {'enabled': True, 'max_concurrency': 2,
                                          'sample_interval_ms': 50, 'cooldown_ms': 50,
                                          'cgroup_memory_path': str(cgroup)}}}
        with server(binary, root, config) as base:
            stats = lambda: request(base, '/v1/metrics')[1]['resource_admission']
            assert stats()['limit'] == 2 and stats()['cgroup_memory_used_bytes'] == 40
            assert finished(base, submit(base, raster))['status'] == 'succeeded'
            current.write_text('96')
            until(lambda: stats()['critical'])
            assert stats()['limit'] == 1
            code, detail = request(base, '/v1/jobs', method='POST', data=json.dumps({'path': str(raster)}).encode())
            assert code == 429 and detail['error'] == 'container memory pressure', (code, detail)
            assert request(base, '/v1/jobs/upload?extension=.ppm', method='POST', data=raster.read_bytes())[0] == 429
            assert request(base, '/healthz')[0] == 200
            assert stats()['critical_rejected_total'] == 2 and stats()['inflight'] == 0
            current.write_text('72')
            until(lambda: not stats()['critical'] and not stats()['memory_pressure'])
            assert finished(base, submit(base, raster))['status'] == 'succeeded'
            assert stats()['inflight'] == 0
        # Keep enough actual HTTP clients offering work to fill the smallest
        # window, including the gaps between completion and replacement.
        config['server']['resource_admission'].update(
            max_concurrency=8)
        backend = ThreadingHTTPServer(('127.0.0.1', 0), OCRHandler)
        thread = threading.Thread(target=backend.serve_forever, daemon=True)
        thread.start()
        config['models']['ocr'] = {'backend': 'http_json', 'instances': 2,
            'inference_aimd': {'enabled': True, 'initial_concurrency': 1,
                'window_ms': 300, 'min_samples': 2, 'settle_ms': 0},
            'endpoint': f'http://127.0.0.1:{backend.server_port}/ocr'}
        try:
            verify_growth(binary, root, config, raster)
            verify_shared(binary, root, config, raster)
        finally:
            backend.shutdown()
            backend.server_close()
            thread.join()
    print('PASS: Resource gate recovers; HTTP AIMD grows from a single slot under load')


def verify_growth(binary, root, config, raster):
    with server(binary, root, config) as base:
        halt = threading.Event()
        body = json.dumps({'path': str(raster)}).encode()
        def load():
            while not halt.is_set():
                code, item = request(base, '/v1/jobs', method='POST', data=body)
                if code == 202:
                    while not halt.is_set():
                        code, state = request(base, '/v1/jobs/' + item['id'])
                        assert code == 200, state
                        if state['status'] == 'succeeded':
                            break
                        assert state['status'] != 'failed', state
                        time.sleep(.005)
                else:
                    assert code == 429 and item['error'] == 'adaptive active job limit reached', item
                    time.sleep(.005)
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            runs = [pool.submit(load) for _ in range(8)]
            try:
                until(lambda: request(base, '/v1/metrics')[1]['models']['ocr']['inference_aimd']['increases_total'] >= 1)
            finally:
                halt.set()
            for run in runs:
                run.result()
        assert request(base, '/v1/metrics')[1]['resource_admission']['limit'] == 8


def verify_shared(binary, root, config, raster):
    # A scalar endpoint with two differently routed clients. Individual AIMD
    # and physical slot limits would both cap the first client at one.
    ocr = config['models']['ocr']
    ocr.update(instances=1, max_concurrent_requests=1)
    config['models']['other'] = dict(ocr, instances=4, max_concurrent_requests=4)
    config['routes']['title'] = {'model': 'other'}
    config['execution'] = {'box_workers': 6}
    boxes = config['models']['layout']['response']['boxes']
    boxes.extend([dict(boxes[0]), dict(boxes[0], type='title')])
    config['endpoint_concurrency'] = {'enabled': True, 'groups': {'shared': {
        'endpoints': [ocr['endpoint']], 'max_concurrent_requests': 2}}}
    with server(binary, root, config) as base:
        with OCRHandler.lock:
            OCRHandler.peak = 0
        result = finished(base, submit(base, raster))
        assert result['status'] == 'succeeded', result
        stats = request(base, '/v1/metrics')[1]
        shared = stats['endpoints']['shared']
        assert shared['completed_total'] == 3 and shared['inflight'] == 0, shared
        assert shared['peak_inflight'] == OCRHandler.peak == 2, shared
        for model in ('ocr', 'other'):
            assert stats['models'][model]['endpoint_group'] == 'shared'
            assert not stats['models'][model]['inference_aimd']['enabled']


if __name__ == '__main__':
    run(str(Path(sys.argv[1]).resolve()))
