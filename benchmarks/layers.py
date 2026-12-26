"""Run four matched layers with and without a deterministic slow last box."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from reportlab.pdfgen.canvas import Canvas


def run(binary):
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        raster = root / "page.ppm"
        raster.write_bytes(b"P6\n600 800\n255\n" + b"\xff" * (600 * 800 * 3))
        pdf = root / "pages.pdf"
        canvas = Canvas(str(pdf), pagesize=(288, 384))  # 600 x 800 at 150 DPI
        for page in range(8):
            canvas.drawString(20, 350, f"sample {page}")
            canvas.showPage()
        canvas.save()
        cases = []
        for tail in (0, 16):
            common = dict(items=1024, cap=48, tail_every=tail, base_ms=12)
            for layer in ("raw", "pool"):
                cases.append(dict(common, layer=layer))
            for workers in (4, 16):
                for layer, source, pages in (("page", raster, 1), ("file", pdf, 8)):
                    cases.append(dict(common, layer=layer, input=str(source), pages=pages,
                                      docs=64 // pages, boxes=16, page_workers=workers))
        path = root / "cases.json"
        path.write_text(json.dumps(cases))
        subprocess.run([binary, str(path)], check=True)


if __name__ == "__main__":
    run(sys.argv[1])
