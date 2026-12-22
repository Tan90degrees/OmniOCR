"""Native PDF rasterization, worker concurrency, recovery and bounded lifetime."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

from PIL import Image
from reportlab.pdfgen.canvas import Canvas
from server_admission_integration import until
from server_integration import finished, request
from server_memory_budget_integration import server, submit, status


def children(pid):
    result = set()
    for file in Path('/proc').glob('[0-9]*/stat'):
        try:
            fields = file.read_text().rsplit(')', 1)[1].split()
            if int(fields[1]) == pid:
                result.add(int(file.parent.name))
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
    return result


def run(cli, api, root):
    config = json.loads((Path(__file__).resolve().parents[1] / 'configs/demo.json').read_text())
    config['execution'].update(document_workers=4)
    config['document'].update(dpi=72, pdfium_workers=2, timeout_seconds=2, pdfium_max_documents=3)
    config['models']['layout']['response']['boxes'] = [{'type': 'image', 'bbox': [0, 0, 1, 1]}]
    source = root / "odd width '测试'.pdf"
    pdf = Canvas(str(source), pagesize=(101, 63))
    pdf.setFillColorRGB(1, 0, 0)
    pdf.rect(0, 0, 101, 63, fill=1, stroke=0)
    pdf.showPage()
    pdf.setPageSize((53, 79))
    pdf.setPageRotation(90)
    pdf.setFillColorRGB(0, 0, 1)
    pdf.rect(0, 0, 100, 100, fill=1, stroke=0)
    pdf.showPage()
    pdf.save()
    path = root / 'config.json'
    path.write_text(json.dumps(config))
    out = root / 'result'
    subprocess.run([cli, '--config', path, '--input', source, '--output', out], check=True, timeout=15)
    pages = json.loads((out / 'result.json').read_text())['pages']
    assert [(p['width'], p['height']) for p in pages] == [(101, 63), (53, 79)], pages
    for page, color in zip(pages, [(255, 0, 0), (0, 0, 255)]):
        with Image.open(out / page['blocks'][0]['asset']) as image:
            assert image.getpixel((25, 25)) == color

    import copy
    fast=copy.deepcopy(config)
    fast["server"]={"fair_pages":True,"stream_results":True,"memory_budget":{"enabled":True,
        "max_pages_per_file":1,"max_result_bytes_per_file":16384}}
    fast["document"].update(shared_frames=True,adaptive_render={"enabled":True,"max_dpi":144},
                            region_render={"enabled":True})
    fast["models"]["layout"]["response"]["boxes"]=[{"type":"formula","bbox":[0,0,.3,.3]}]
    fast["postprocess"]={"cross_page_tables":{"enabled":True}}
    long_pdf=root/"multi.pdf"
    pdf=Canvas(str(long_pdf),pagesize=(100,100))
    for n in range(20):
        pdf.drawString(10,50,str(n))
        pdf.showPage()
    pdf.save()
    with server(api,root,fast) as base:
        job=submit(base,long_pdf)
        result=finished(base,job)
        assert result["status"]=="succeeded",result
        pages=request(base,f"/v1/jobs/{job}/result")[1]
        if isinstance(pages,bytes):
            pages=json.loads(pages)
        assert [p["page"] for p in pages["pages"]]==list(range(1,21))
        assert all(p["width"]==200 and p["blocks"][0]["text"] for p in pages["pages"])
        stats=request(base,"/v1/metrics")[1]["pdfium"]
        assert stats["shared_frames"]>=20 and stats["region_renders"]>0 and stats["yields"]>=1,stats
        assert result["memory_budget"]["bytes"]==0

    with server(api, root, config, with_pid=True) as (base, pid):
        def metrics():
            return request(base, '/v1/metrics')[1]['pdfium']

        def success():
            result = finished(base, submit(base, source))
            assert result['status'] == 'succeeded', result

        success()
        stats = request(base, '/v1/metrics')[1]
        main_heap = stats['allocator']
        worker_heap, = stats['pdfium']['worker_allocators']
        assert main_heap['name'] == worker_heap['name']
        if main_heap['name'] == 'jemalloc':
            for policy, arenas in [(main_heap, 32), (worker_heap, 2)]:
                assert policy['arenas'] == arenas and policy['background_thread'], policy
                assert policy['stats_available'] and not policy['control_errors_total'], policy
        worker, = children(pid)
        success()
        assert children(pid) == {worker} and metrics()['starts'] == 1
        os.kill(worker, signal.SIGSTOP)
        stalled = submit(base, source)
        until(lambda: metrics()['active'] == 1)
        success()
        assert metrics()['peak_active'] == 2
        assert 'timed out' in finished(base, stalled)['error']
        assert metrics()['timeouts'] == 1 and worker not in children(pid)
        success()
        # Freeze both slots; cancel a queued file and a live render independently.
        frozen = children(pid)
        assert len(frozen) == 2
        for child in frozen:
            os.kill(child, signal.SIGSTOP)
        jobs = [submit(base, source) for _ in range(2)]
        until(lambda: metrics()['active'] == 2)
        jobs.append(submit(base, source))
        until(lambda: metrics()['waiting'] == 1)
        for job in (jobs[2], jobs[0]):
            assert request(base, f'/v1/jobs/{job}/cancel', method='POST', data=b'')[0] in (200, 202)
            until(lambda: status(base, job)['status'] == 'cancelled')
        for child in frozen & children(pid):
            os.kill(child, signal.SIGKILL)
        assert finished(base, jobs[1])['status'] == 'failed'
        for _ in range(3):
            success()
        assert metrics()['recycled'] >= 1 and not children(pid)
        bad = root / 'password.pdf'
        pdf = Canvas(str(bad), encrypt='test-only')
        pdf.drawString(20, 20, 'private')
        pdf.save()
        assert 'password' in finished(base, submit(base, bad))['error']
        success()
        remaining = children(pid)
    assert all(not Path(f'/proc/{p}').exists() for p in remaining)
    print('PASS: PDFium RGB, rotation, reuse, concurrency, timeout, crash, cancellation and recycling')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as folder:
        run(*sys.argv[1:], Path(folder))
