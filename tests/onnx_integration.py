"""Generate tiny real ONNX graphs and execute the C++ ONNX Runtime path."""
import json
import subprocess
import sys
import tempfile
from pathlib import Path
import onnx
from onnx import TensorProto, helper


def graph(path, shape, data):
    output = helper.make_tensor('constant', TensorProto.FLOAT, shape, data)
    model = helper.make_model(helper.make_graph(
        [helper.make_node('Constant', [], ['output'], value=output)], 'fixture',
        [helper.make_tensor_value_info('image', TensorProto.FLOAT, [1, 3, 2, 2])],
        [helper.make_tensor_value_info('output', TensorProto.FLOAT, shape)]),
        opset_imports=[helper.make_opsetid('', 13)], ir_version=8)
    onnx.checker.check_model(model)
    onnx.save(model, path)


def batch_graph(path, batch):
    dimension = batch if batch else 'dynamic_batch'
    value = helper.make_tensor_value_info('logits', TensorProto.FLOAT, [dimension, 4, 3])
    output = helper.make_tensor_value_info('output', TensorProto.FLOAT, [dimension, 4, 3])
    model = helper.make_model(helper.make_graph(
        [helper.make_node('Identity', ['logits'], ['output'])], 'batch_fixture', [value], [output]),
        opset_imports=[helper.make_opsetid('', 13)], ir_version=8)
    onnx.checker.check_model(model)
    onnx.save(model, path)


def check_v4(binary, root):
    # A single real page plus a padded tail, with unequal per-page row counts.
    config = json.loads((Path(__file__).resolve().parents[1] /
                         'configs/doclayout-v4-paddle-vl.v2.json').read_text())
    cfg = config['executors']['layout']
    cfg.update(path='v4.onnx', batch_size=2, max_batch_wait_ms=1)
    config['executors']['ocr'] = {'backend': 'mock', 'response': {'text': 'ok'}}
    config['pipeline']['routes']['table'] = {'model': 'vl'}
    f = TensorProto.FLOAT
    inputs = [helper.make_tensor_value_info(name, f, shape) for name, shape in
              [('image', [2, 3, 800, 800]), ('im_shape', [2, 2]), ('scale_factor', [2, 2])]]
    # The first and third detections use the same quad and query, with different classes.
    rows = [22,.95, 1,1, 9,1, 8,4, 1,4,
            21,.91, 1,5, 19,5, 19,9, 1,9,
            0,.7, 1,1, 9,1, 8,4, 1,4,
            6,.99, 1,1, 9,1, 8,4, 1,4]
    tensors = [('det', f, [4,10], rows), ('count', TensorProto.INT32, [2], [3,1]),
               ('query', TensorProto.INT64, [2,3], [2,0,2, 1,0,0]),
               ('rel', f, [2,3,3], [0]*18),
               ('next', f, [2,3,3], [0,0,4, 0,0,0, 1,0,0] + [0]*9)]
    def execute(name, success=True):
        nodes = [helper.make_node('Constant', [], [key], value=helper.make_tensor(key, t, shape, data))
                 for key, t, shape, data in tensors]
        outputs = [helper.make_tensor_value_info(key, t, shape) for key, t, shape, _ in tensors]
        model = helper.make_model(helper.make_graph(nodes, 'v4', inputs, outputs),
                                  opset_imports=[helper.make_opsetid('', 13)], ir_version=8)
        onnx.checker.check_model(model)
        onnx.save(model, root/'v4.onnx')
        (root/'v4.json').write_text(json.dumps(config))
        run = subprocess.run([binary, '--config', str(root/'v4.json'), '--input', str(root/'image.ppm'),
                              '--output', str(root/name)], capture_output=True, timeout=30)
        if not success:
            assert run.returncode and b'query index' in run.stderr, run
            return
        assert run.returncode == 0, run.stderr
        return json.loads((root/name/'result.json').read_text())['pages'][0]['blocks']

    blocks = execute('v4')
    assert [(b['type'], b['reading_order']) for b in blocks] == [('table', 0), ('text', 1)]
    assert blocks[1]['bbox'] == [1,1,9,4] and blocks[1]['polygon'][2] == [8,4]
    assert all(b['text'] == 'ok' for b in blocks)
    cfg['decoder']['layout_nms'] = False
    assert len(execute('duplicates')) == 3
    tensors[2][3][0] = 3
    execute('bad-query', False)


def run(binary):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        graph(root / 'layout.onnx', [1, 6], [0, .95, 0, 0, 20, 10])
        graph(root / 'rec.onnx', [1, 4, 3], [0,1,0, 0,1,0, 1,0,0, 0,0,1])
        (root / 'image.ppm').write_bytes(b'P6\n20 10\n255\n' + b'\xff' * 600)
        check_v4(binary, root)
        def local(path, decoder, instances=1):
            return {'backend': 'onnx', 'path': path, 'instances': instances,
                    'preprocess': {'width': 2, 'height': 2},
                    'inputs': [{'name': 'image', 'source': 'image'}], 'decoder': decoder}
        config = {
            'version': 1, 'layout': {'provider': 'paddle', 'model': 'layout'},
            'models': {'layout': local('layout.onnx', {'type': 'paddle_layout', 'labels': ['text']}),
                       'recognizer': local('rec.onnx', {'type': 'ctc', 'vocabulary': ['', 'A', '中']}, 2)},
            'routes': {'text': {'model': 'recognizer'}}}
        (root / 'config.json').write_text(json.dumps(config))
        # Different cwd verifies config-relative paths.
        subprocess.run([binary, '--config', str(root / 'config.json'), '--input', str(root / 'image.ppm'),
                        '--output', str(root / 'out')], cwd='/', check=True, timeout=30)
        result = json.loads((root / 'out/result.json').read_text())
        assert result['pages'][0]['blocks'][0]['text'] == 'A中'
        # One configured instance can expose several independent local engine
        # handles to parallel page workers (these each load their own weights).
        config['models']['recognizer'].update(instances=1, max_concurrent_requests=3)
        (root / 'config.json').write_text(json.dumps(config))
        jobs = {'options': {'page_workers': 3, 'max_active_documents': 3,
                            'max_queued_pages': 3},
                'jobs': [{'input': str(root / 'image.ppm'),
                          'output': str(root / f'parallel-{i}')} for i in range(3)]}
        (root / 'jobs.json').write_text(json.dumps(jobs))
        subprocess.run([binary, '--config', str(root / 'config.json'), '--batch', str(root / 'jobs.json')],
                       check=True, timeout=30)
        for job in jobs['jobs']:
            assert json.loads((Path(job['output']) / 'result.json').read_text())['pages'][0]['blocks'][0]['text'] == 'A中'
        config['models']['recognizer']['preprocess']['width'] = 3
        (root / 'config.json').write_text(json.dumps(config))
        failure = subprocess.run([binary, '--config', str(root / 'config.json'), '--input', str(root / 'image.ppm'),
                                  '--output', str(root / 'bad')], capture_output=True, timeout=30)
        assert failure.returncode == 1 and b'shape mismatch' in failure.stderr
        logits = [0,1,0, 0,1,0, 1,0,0, 0,0,1]
        batch_graph(root/'dynamic.onnx', 0)
        batch_graph(root/'static4.onnx', 4)
        boxes = [{'type': 'text', 'bbox': [0,0,1,1]} for _ in range(4)]
        batched = {'version': 1, 'execution': {'workers': 4},
            'layout': {'provider': 'normalized', 'model': 'layout', 'coordinates': 'normalized'},
            'models': {'layout': {'backend': 'mock', 'response': {'boxes': boxes}},
                'ocr': local('dynamic.onnx', {'type': 'ctc', 'vocabulary': ['', 'A', '中']})},
            'routes': {'text': {'model': 'ocr'}}}
        batched['models']['ocr']['inputs'] = [{'name': 'logits', 'source': 'constant',
            'shape': [1,4,3], 'data': logits}]
        batched['models']['ocr'].update(batch_size=4, max_batch_wait_ms=100)
        (root/'config.json').write_text(json.dumps(batched))
        subprocess.run([binary, '--config', str(root/'config.json'), '--input', str(root/'image.ppm'),
                        '--output', str(root/'dynamic')], check=True, timeout=30)
        result = json.loads((root/'dynamic/result.json').read_text())
        assert [block['text'] for block in result['pages'][0]['blocks']] == ['A中'] * 4
        # A static exported batch of four must also accept a one-item tail.
        batched['models']['ocr']['path'] = 'static4.onnx'
        batched['models']['layout']['response']['boxes'] = boxes[:1]
        (root/'config.json').write_text(json.dumps(batched))
        subprocess.run([binary, '--config', str(root/'config.json'), '--input', str(root/'image.ppm'),
                        '--output', str(root/'static')], check=True, timeout=30)
        result = json.loads((root/'static/result.json').read_text())
        assert result['pages'][0]['blocks'][0]['text'] == 'A中'
        batched['models']['ocr']['path'] = 'rec.onnx'
        (root/'config.json').write_text(json.dumps(batched))
        failure = subprocess.run([binary, '--config', str(root/'config.json'), '--validate'],
                                 capture_output=True, timeout=30)
        # Validation checks JSON; native shape compatibility is checked at model construction.
        assert failure.returncode == 0
        failure = subprocess.run([binary, '--config', str(root/'config.json'), '--input', str(root/'image.ppm'),
                                  '--output', str(root/'bad-batch')], capture_output=True, timeout=30)
        assert failure.returncode == 1 and b'static input batch dimension' in failure.stderr
    print('PASS: native ONNX layout/CTC, parallel handles, full dynamic batch, static padded tail and shape validation')


if __name__ == '__main__':
    run(str(Path(sys.argv[1]).resolve()))
