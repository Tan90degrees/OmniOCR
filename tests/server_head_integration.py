"""Head assets must stay out of ordinary jobs and Markdown, including spooled jobs."""
from io import BytesIO
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from PIL import Image
from server_integration import finished, request
from server_memory_budget_integration import server

with TemporaryDirectory() as folder:
    root = Path(folder)
    path = root / 'test.png'
    Image.new('RGB', (80, 40), 'red').save(path)
    config = json.loads((Path(__file__).resolve().parents[1] / 'configs/demo.json').read_text())
    config['models']['layout']['response']['boxes'] = [
        {'type': 'text', 'bbox': [0, 0, .5, .25], 'rotation': 90}]
    config['execution']['box_workers'] = 2
    config['output'] = {'schema_version': 1}
    body = json.dumps({'path': str(path)}).encode()
    for stream in (False, True):
        config['server'] = {'stream_results': stream, 'memory_budget': {'enabled': True}}
        with server(sys.argv[1], root, config) as base:
            def post(route, data):
                return request(base, '/v1/jobs' + route, method='POST', data=data)

            assert post('?head=bad', body)[0] == 400
            jobs = [post('', body), post('?head=1', body),
                    post('/upload?extension=.png&head=1', path.read_bytes())]
            for i, (code, job) in enumerate(jobs):
                assert code == 202, job
                state = finished(base, job['id'])
                assert state['status'] == 'succeeded' and state['memory_budget']['bytes'] == 0, state
                url = '/v1/jobs/' + job['id']
                result = request(base, url + '/result')[1]
                if isinstance(result, bytes):
                    result = json.loads(result)
                block = result['pages'][0]['blocks'][0]
                assert not block['asset'] and block['text']
                preview = url + '/assets/head-page-1.png'
                if i == 0:
                    assert 'head' not in state and result['schema_version'] == 1
                    assert 'extensions' not in block and request(base, preview)[0] != 200
                    normal = request(base, url + '/result?format=markdown')[1]
                else:
                    assert state['head'] and state['pipeline'] == 'two_stage'
                    assert request(base, url + '/result?format=markdown')[1] == normal
                    assert Image.open(BytesIO(request(base, preview)[1])).size == (80, 40)
                    crop = block['extensions']['omniocr.head']
                    assert crop['bounds'] == [0, 0, 40, 10], crop
                    assert Image.open(BytesIO(request(base, url + '/' + crop['asset'])[1])).size == (10, 40)
                assert request(base, url, method='DELETE')[0] == 204
                assert request(base, preview)[0] == 404
    config['server']['allow_head'] = False
    with server(sys.argv[1], root, config) as base:
        assert request(base, '/v1/jobs?head=1', method='POST', data=body)[0] == 403
    one = {'version': 2, 'executors': {'api': {'backend': 'mock', 'response': {'text': '# Page'}}},
           'models': {'reader': {'executor': 'api', 'adapter': 'page.markdown'}},
           'pipeline': {'mode': 'single_stage', 'page': {'model': 'reader'}}}
    with server(sys.argv[1], root, one) as base:
        code, job = request(base, '/v1/jobs?head=1', method='POST', data=body)
        state = finished(base, job['id'])
        assert state['pipeline'] == 'single_stage' and state['status'] == 'succeeded', state
        url = '/v1/jobs/' + job['id']
        assert request(base, url + '/assets/head-page-1.png')[0] == 200
        assert request(base, url + '/assets/head-crop-1-0.png')[0] != 200
print('PASS: head upload/path, rotated crop, streaming, single stage, opt-out and isolation')
