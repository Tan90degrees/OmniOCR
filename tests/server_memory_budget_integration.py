"""Exercise file-level reservations before allocation and through cancellation."""
import copy
from contextlib import contextmanager
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import zipfile
from http.server import ThreadingHTTPServer

from PIL import Image
from reportlab.pdfgen.canvas import Canvas
from server_admission_integration import Backend, until
from server_integration import finished, ready, request


@contextmanager
def server(binary, root, config, *, with_pid=False, pass_fds=()):
    with tempfile.TemporaryDirectory(dir=root) as folder:
        state = Path(folder)
        (state / 'config.json').write_text(json.dumps(config))
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        base = f'http://127.0.0.1:{port}'
        cmd = [binary, '--config', str(state / 'config.json'), '--data-dir', str(state / 'data'),
               '--allowed-input-root', str(root), '--port', str(port)]
        with open(state / 'log', 'w+') as log:
            proc = subprocess.Popen(cmd, stdout=log, stderr=log, pass_fds=pass_fds)
            try:
                ready(base, proc)
                yield (base, proc.pid) if with_pid else base
            except BaseException:
                log.seek(0)
                print(log.read(), file=sys.stderr)
                raise
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                assert proc.returncode == 0, proc.returncode


def metrics(base):
    return request(base, '/v1/metrics')[1]['memory_budget']


def submit(base, path):
    code, value = request(base, '/v1/jobs', method='POST', data=json.dumps({'path': str(path)}).encode())
    assert code == 202, value
    return value['id']


def status(base, job):
    return request(base, '/v1/jobs/' + job)[1]


def empty(base):
    until(lambda: metrics(base)['bytes'] == 0 and all(
        s['leases'] == 0 and s['waiting'] == 0 for s in metrics(base)['stages'].values()))


def expect_failure(base, job, stage):
    result = finished(base, job)
    assert result['status'] == 'failed' and f'memory budget {stage}:' in result['error'], result
    assert result['memory_budget']['stages'][stage]['rejected_total'] == 1, result
    return result['memory_budget']


def cancel(base, job):
    assert request(base, f'/v1/jobs/{job}/cancel', method='POST', data=b'')[0] in (200, 202)
    until(lambda: status(base, job)['status'] == 'cancelled')
    assert status(base, job)['memory_budget']['bytes'] == 0


class CancelAwareBackend(Backend):
    def do_POST(self):
        try:
            super().do_POST()
        except (BrokenPipeError, ConnectionResetError):
            pass


def run(binary):
    backend = ThreadingHTTPServer(('127.0.0.1', 0), CancelAwareBackend)
    backend.daemon_threads = True
    backend.entered, backend.release = threading.Event(), threading.Event()
    thread = threading.Thread(target=backend.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory() as dirname:
            root = Path(dirname)
            raster = root / 'small.ppm'
            raster.write_bytes(b'P6\n16 16\n255\n' + bytes([10, 20, 30]) * 256)
            huge = root / 'header-only.ppm'
            huge.write_bytes(b'P6\n1200 1200\n255\n')
            large_pdf = root / 'large.pdf'
            make_pdf = Canvas(str(large_pdf), pagesize=(700, 900))
            make_pdf.drawString(10, 30, 'oversized rendered page')
            make_pdf.save()
            small_pdf = root / 'small.pdf'
            make_pdf = Canvas(str(small_pdf), pagesize=(72, 72))
            make_pdf.drawString(10, 30, 'fits')
            make_pdf.save()
            tiff = root / 'three.tiff'
            frames = [Image.new('RGB', (16, 16), c) for c in ['white', 'grey', 'black']]
            frames[0].save(tiff, save_all=True, append_images=frames[1:])
            office = root / 'expanded.docx'
            with zipfile.ZipFile(office, 'w', zipfile.ZIP_DEFLATED) as archive:
                archive.writestr('word/document.xml', 'x' * 250_000)
            config = {
                'version': 1,
                'document': {'soffice': '/converter-must-not-start'},
                'layout': {'provider': 'normalized', 'model': 'layout'},
                'models': {
                    'layout': {'backend': 'mock', 'response': {'boxes': [{'type': 'text', 'bbox': [0, 0, 16, 16]}]}},
                    'ocr': {'backend': 'http_json', 'instances': 2, 'max_response_bytes': 4096,
                            'endpoint': f'http://127.0.0.1:{backend.server_port}/ocr'}},
                'routes': {'text': {'model': 'ocr'}},
                'execution': {'box_workers': 4, 'page_workers': 4, 'document_workers': 2, 'on_error': 'record',
                              'async_recognition': {'enabled': True, 'workers': 2}},
                'server': {'memory_budget': {'enabled': True, 'page_bytes': 1 << 20, 'box_bytes': 300_000,
                                             'input_bytes': 500_000, 'conversion_base_bytes': 64_000,
                                             'pdf_base_bytes': 64_000, 'max_pages_per_file': 1,
                                             'max_boxes_per_file': 1, 'wait_timeout_ms': 3000}}}
            # A single page producer must feed both inference slots while
            # the first page is blocked and its source lease has been freed.
            overlap = copy.deepcopy(config)
            overlap['execution'].update(page_workers=1)
            overlap['server']['memory_budget'].update(box_bytes=1 << 20, max_boxes_per_file=3)
            with server(binary, root, overlap) as base:
                job = submit(base, tiff)
                try:
                    until(lambda: request(base, '/v1/metrics')[1]['models']['ocr']['inflight'] == 2)
                    until(lambda: metrics(base)['stages']['page']['leases'] == 0)
                    assert status(base, job)['pages_completed'] == 0
                finally:
                    backend.release.set()
                assert finished(base, job)['pages_completed'] == 3
                empty(base)
            backend.entered.clear()
            backend.release.clear()
            with server(binary, root, config) as base:
                first = submit(base, raster)
                assert backend.entered.wait(5)
                queued = submit(base, raster)
                until(lambda: metrics(base)['stages']['box']['waiting'] == 1)
                snapshot = metrics(base)
                live = status(base, first)['memory_budget']
                assert live['stages']['page']['leases'] == 0, live
                assert live['stages']['page']['bytes'] == 0, live
                box = snapshot['stages']['box']
                assert box['leases'] == 2 and box['deferred_count'] == 1, snapshot
                assert 0 < box['execution_bytes'] == box['workspace_headroom_bytes'], snapshot
                assert box['bytes'] == box['execution_bytes'] + 2 * 768, snapshot
                assert snapshot['stages']['page']['leases'] == 0, snapshot
                for stage in snapshot['stages'].values():
                    assert stage['peak_bytes'] <= stage['limit_bytes'], snapshot
                # Both a waiter and a running async crop can be cancelled.
                # Running crop charges are returned only after the request exits.
                cancel(base, queued)
                cancel(base, first)
                backend.release.set()
                empty(base)
                next_job = submit(base, tiff)
                result = finished(base, next_job)
                assert result['status'] == 'succeeded' and result['pages_completed'] == 3, result
                assert result['memory_budget']['peak_bytes'] > 0 and result['memory_budget']['bytes'] == 0, result
                assert result['memory_budget']['stages']['finalize']['peak_bytes'] > 0, result
                payload = request(base, f'/v1/jobs/{next_job}/result')[1]
                if isinstance(payload, bytes):
                    payload = json.loads(payload)
                assert [p['page'] for p in payload['pages']] == [1, 2, 3], payload
                # This file has only an image header: reject by dimensions
                # before trying to decode its intentionally absent pixels.
                assert finished(base, submit(base, small_pdf))['status'] == 'succeeded'
                oversized = expect_failure(base, submit(base, huge), 'page')
                assert oversized['pages_total'] == 1
                page = oversized['stages']['page']
                assert page['largest_request_bytes'] > page['limit_bytes'] and page['peak_bytes'] == 0, page
                assert expect_failure(base, submit(base, large_pdf), 'page')['pages_total'] == 1
                office_profile = expect_failure(base, submit(base, office), 'input')
                assert office_profile['zip_declared_expanded_bytes'] == 250_000, office_profile
                assert office_profile['source_bytes'] < 1024, office_profile
                empty(base)
            # A long PDF waiting for OCR must release the only reader and
            # renderer. A second file can then enter an independent model slot.
            fair = copy.deepcopy(config)
            fair['execution'].update(document_workers=1)
            fair['document'].update(pdfium_workers=1)
            fair['server'].update(fair_pages=True, stream_results=True)
            fair['server']['memory_budget'].update(box_bytes=1 << 20, page_bytes=2 << 20)
            multi = root / 'long.pdf'
            writer = Canvas(str(multi), pagesize=(72, 72))
            for n in range(5):
                writer.drawString(10, 30, str(n))
                writer.showPage()
            writer.save()
            backend.entered.clear()
            backend.release.clear()
            with server(binary, root, fair) as base:
                first = submit(base, multi)
                assert backend.entered.wait(5)
                second = submit(base, small_pdf)
                try:
                    until(lambda: request(base, '/v1/metrics')[1]['models']['ocr']['inflight'] == 2)
                    assert status(base, first)['pages_completed'] == 0
                finally:
                    backend.release.set()
                assert finished(base, second)['status'] == 'succeeded'
                assert finished(base, first)['pages_completed'] == 5
                empty(base)
            count_limited = copy.deepcopy(config)
            count_limited['models']['layout']['response']['boxes'] *= 2
            count_limited['server']['memory_budget']['box_bytes'] = 1 << 20
            backend.release.clear()
            backend.entered.clear()
            with server(binary, root, count_limited) as base:
                job = submit(base, raster)
                assert backend.entered.wait(5)
                until(lambda: status(base, job)['memory_budget']['stages']['box']['waiting'] == 1)
                active = metrics(base)['stages']['box']
                assert active['leases'] == 1 and active['bytes'] * 2 <= active['limit_bytes'], active
                backend.release.set()
                assert finished(base, job)['status'] == 'succeeded'
                empty(base)
            timeout = copy.deepcopy(config)
            timeout['server']['memory_budget']['wait_timeout_ms'] = 500
            backend.release.clear()
            backend.entered.clear()
            with server(binary, root, timeout) as base:
                first = submit(base, raster)
                assert backend.entered.wait(5)
                waiting = submit(base, raster)
                rejected = expect_failure(base, waiting, 'box')['stages']['box']
                assert rejected['waited_total'] == 1, rejected
                backend.release.set()
                assert finished(base, first)['status'] == 'succeeded'
                empty(base)
            for key, stage in [('box_bytes', 'box'), ('max_box_bytes_per_file', 'box'),
                               ('max_page_bytes_per_file', 'page'), ('max_result_bytes_per_file', 'result'),
                               ('finalize_bytes', 'finalize')]:
                limited = copy.deepcopy(config)
                limited['server']['memory_budget'][key] = 1
                with server(binary, root, limited) as base:
                    expect_failure(base, submit(base, raster), stage)
                    empty(base)
            print('PASS: per-file page and crop bounds, global byte credits, cancellation, preflight, finalization and oversized rejection')
    finally:
        backend.release.set()
        backend.shutdown()
        backend.server_close()
        thread.join()


if __name__ == '__main__':
    run(str(Path(sys.argv[1]).resolve()))
