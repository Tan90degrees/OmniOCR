"""Run both model graphs over real HTTP and verify geometry, budgets and fallback."""
import copy
from email import policy
from email.parser import BytesParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from PIL import Image
from server_integration import finished, request
from server_memory_budget_integration import server, submit


class Models(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        sample = {'path': self.path}
        if self.path == '/page':
            headers = ('Content-Type: ' + self.headers['Content-Type'] + '\r\n\r\n').encode()
            mime = BytesParser(policy=policy.default).parsebytes(headers + body)
            fields = {part.get_param('name', header='Content-Disposition'): part.get_payload(decode=True)
                      for part in mime.iter_parts()}
            with Image.open(BytesIO(fields['document'])) as image:
                sample['size'] = image.size
                sample['rgb'] = image.getpixel((0, 0))
            sample.update(task=fields['task'], locale=fields['locale'])
            result = {'data': {'blocks': [
                {'type': 'table', 'bbox': [0, 0, 4, 3], 'order': 5, 'text': '<table></table>'},
                {'type': 'text', 'bbox': [4, 3, 8, 6], 'polygon': [[4, 3], [8, 3], [8, 6], [4, 6]],
                 'order': 1, 'text': 'line'},
                {'type': 'footer', 'bbox': [0, 5, 4, 6], 'order': None, 'text': 'footer'},
            ]}}
        elif self.path == '/chat':
            data = json.loads(body)
            sample['model'] = data['model']
            sample['prompt'] = data['messages'][-1]['content'][-1]['text']
            assert data['messages'][-1]['content'][0]['image_url']['url'].startswith('data:image/png;base64,')
            content = json.dumps({'blocks': [{'type': 'text', 'bbox': [0, 0, 1, 1], 'text': 'chat block'}]})
            result = {'choices': [{'message': {'content': content}, 'finish_reason': 'stop'}]}
        elif self.path == '/text':
            result = '## Page Markdown'
        else:
            data = json.loads(body)
            sample['size'] = data['width'], data['height']
            sample['prompt'] = data['prompt']
            result = {'plain': {'value': 42}, 'backup': {'text': '<fcel>cell<nl>'}}
        with self.server.lock:
            self.server.samples.append(sample)
        payload = result.encode() if isinstance(result, str) else json.dumps(result).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


def read_result(url, job):
    code, raw = request(url, f'/v1/jobs/{job}/result')
    assert code == 200, raw
    return (json.loads(raw) if isinstance(raw, bytes) else raw)['pages'][0]['blocks']


def main(cli, rest):
    backend = ThreadingHTTPServer(('127.0.0.1', 0), Models)
    backend.lock, backend.samples = threading.Lock(), []
    worker = threading.Thread(target=backend.serve_forever, daemon=True)
    worker.start()
    endpoint = f'http://127.0.0.1:{backend.server_port}'
    try:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            raster = root / 'source.png'
            Image.new('RGB', (16, 12), (200, 10, 30)).save(raster)
            shared = {'version': 2, 'output': {'schema_version': 2},
                      'server': {'memory_budget': {'enabled': True},
                                 'admission_aimd': {'enabled': True}},
                      'execution': {'async_recognition': {'enabled': True, 'workers': 2}}}
            one = dict(shared, executors={'api': {
                'backend': 'http_multipart', 'endpoint': endpoint + '/page', 'image_field': 'document',
                'prompt_field': 'task', 'form_fields': {'locale': 'zh'},
                'input_resize': {'max_width': 8}}},
                models={'reader': {'executor': 'api', 'adapter': 'page.blocks', 'response_path': '/data',
                                   'prompt': 'read whole page',
                                   'preprocess': {'resize': [12, 9], 'adapter': 'grayscale'}}},
                pipeline={'mode': 'single_stage', 'page': {'model': 'reader'}})
            with server(rest, root, one) as url:
                job = submit(url, raster)
                result = finished(url, job)
                assert result['status'] == 'succeeded', result
                assert result['memory_budget']['stages']['page']['peak_bytes'] > 0, result
                assert result['memory_budget']['bytes'] == 0, result
                metrics = request(url, '/v1/metrics')[1]
                assert metrics['models']['api']['completed_total'] == 1, metrics
                blocks = read_result(url, job)
                assert [b['type'] for b in blocks] == ['text', 'table', 'footer'], blocks
                assert blocks[0]['bbox'] == [8, 6, 16, 12] and blocks[0]['polygon'][-1] == [8, 12], blocks
                assert blocks[0]['source_index'] == 1 and blocks[0]['model'] == 'reader', blocks
                assert blocks[2]['reading_order'] is None, blocks
                assert backend.samples == [{'path': '/page', 'size': (8, 6), 'rgb': (69, 69, 69),
                                            'task': b'read whole page', 'locale': b'zh'}], backend.samples

            two = dict(shared, executors={
                'layout_engine': {'backend': 'mock', 'response': {'boxes': [
                    {'type': 'text', 'bbox': [0, 0, 1, 1]}]}},
                'ocr_engine': {'backend': 'http_json', 'endpoint': endpoint + '/crop'}},
                models={
                    'layout': {'executor': 'layout_engine', 'adapter': 'normalized'},
                    'primary': {'executor': 'ocr_engine', 'adapter': 'text', 'response_path': '/plain',
                                'preprocess': {'resize': [8, 6]}, 'prompt': 'primary'},
                    'backup': {'executor': 'ocr_engine', 'adapter': 'table.otsl', 'response_path': '/backup',
                               'preprocess': {'resize': [6, 4]}, 'prompt': 'backup'}},
                pipeline={'mode': 'two_stage', 'layout': {'model': 'layout', 'coordinates': 'normalized'},
                          'routes': {'text': {'models': ['primary', 'backup']}}})
            with server(rest, root, two) as url:
                job = submit(url, raster)
                result = finished(url, job)
                assert result['status'] == 'succeeded', result
                block, = read_result(url, job)
                assert block['model'] == 'backup' and '<td>cell</td>' in block['text'], block
                assert block['raw_text'] == '<fcel>cell<nl>', block
                assert backend.samples[1:] == [
                    {'path': '/crop', 'size': (8, 6), 'prompt': 'primary'},
                    {'path': '/crop', 'size': (6, 4), 'prompt': 'backup'}], backend.samples
                engines = request(url, '/v1/metrics')[1]['models']
                assert set(engines) == {'layout_engine', 'ocr_engine'}, engines
                assert engines['ocr_engine']['completed_total'] == 2, engines

            chat = copy.deepcopy(one)
            chat['models']['reader'] = {'executor': 'api', 'adapter': 'page.json_blocks',
                                        'prompt': 'return JSON blocks'}
            chat['executors']['api'] = {'backend': 'openai_chat', 'endpoint': endpoint + '/chat',
                                        'served_model': 'whole-page'}
            chat['pipeline']['page']['coordinates'] = 'normalized'
            with server(rest, root, chat) as url:
                job = submit(url, raster)
                result = finished(url, job)
                assert result['status'] == 'succeeded', result
                block, = read_result(url, job)
                assert block['bbox'] == [0, 0, 16, 12] and block['text'] == 'chat block', block
                assert backend.samples[-1] == {'path': '/chat', 'model': 'whole-page', 'prompt': 'return JSON blocks'}

            text = copy.deepcopy(one)
            text['models']['reader'] = {'executor': 'api', 'adapter': 'page.markdown'}
            text['executors']['api'] = {'backend': 'http_multipart', 'endpoint': endpoint + '/text',
                                        'response_format': 'text'}
            config = root / 'cli.json'
            config.write_text(json.dumps(text))
            subprocess.run([cli, '--config', str(config), '--input', str(raster),
                            '--output', str(root / 'output')], check=True)
            assert '## Page Markdown' in (root / 'output' / 'result.md').read_text()
            for invalid in (
                {'mode': 'single_stage', 'page': {'model': 'reader'}, 'routes': {}},
                {'mode': 'two_stage', 'page': {'model': 'reader'}},
                {'mode': 'single_stage', 'page': {'model': 'reader', 'adapter': 'text'}},
            ):
                text['pipeline'] = invalid
                config.write_text(json.dumps(text))
                assert subprocess.run([cli, '--config', str(config), '--validate'],
                                      capture_output=True).returncode != 0
    finally:
        backend.shutdown()
        backend.server_close()
        worker.join()
    print('PASS: multipart page markup and geometry, independent bindings, shared-pool fallback and REST memory accounting')


if __name__ == '__main__':
    main(*(str(Path(x).resolve()) for x in sys.argv[1:3]))
