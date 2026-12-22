"""Exercise leases against a blocked HTTP backend and the shipped client."""
import json
from http.server import ThreadingHTTPServer
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

from server_admission_integration import until
from server_integration import request
from server_memory_budget_integration import server, submit, status


def run(binary, backend, root):
    src = root / "sample.ppm"
    src.write_bytes(b"P6\n20 20\n255\n" + b"\xff" * 1200)
    config = {
        "version": 1,
        "execution": {"page_workers": 1, "document_workers": 1},
        "layout": {"provider": "normalized", "model": "layout", "coordinates": "normalized"},
        "models": {
            "layout": {"backend": "mock", "response": {"boxes": [{"type": "text", "bbox": [0, 0, 1, 1]}]}},
            "ocr": {"backend": "http_json", "endpoint": f"http://127.0.0.1:{backend.server_port}/ocr"}},
        "routes": {"text": {"model": "ocr"}},
        "server": {"job_lease": {"enabled": True, "timeout_seconds": 1},
                   "memory_budget": {"enabled": True}}}
    with server(binary, root, config) as base:
        running = submit(base, src)
        assert backend.entered.wait(3)
        code, uploaded = request(base, "/v1/jobs/upload?extension=.ppm", method="POST", data=src.read_bytes())
        assert code == 202 and uploaded["job_lease"]["timeout_seconds"] == 1
        second = uploaded["id"]
        # Keep the running job alive while the abandoned page expires.
        for _ in range(7):
            time.sleep(.2)
            assert status(base, running)["job_lease"]["remaining_ms"] > 0
            request(base, "/v1/jobs")
        until(lambda: request(base, "/v1/metrics")[1]["job_lease"]["expired_total"] == 1)
        until(lambda: status(base, second)["status"] == "cancelled")
        assert request(base, f"/v1/jobs/{second}/renew", method="POST", data=b"")[0] == 409
        # No more client polls: timer alone cancels the running request.
        until(lambda: request(base, "/v1/metrics")[1]["active_jobs"] == 0, 7)
        metrics = request(base, "/v1/metrics")[1]
        assert metrics["job_lease"]["expired_total"] == 2 and metrics["job_lease"]["active"] == 0
        assert metrics["memory_budget"]["bytes"] == metrics["inflight_upload_bytes"] == 0
        assert status(base, running)["error"] == "job lease expired"
        assert backend.calls == 1
    client = Path(__file__).resolve().parents[1] / "examples/async_client.py"
    for auto in (True, False):
        config["server"]["job_lease"]["renew_on_poll"] = auto
        backend.entered.clear()
        backend.release.clear()
        with server(binary, root, config) as base:
            output = root / ("output.json" if auto else "output.md")
            args = [sys.executable, str(client), str(src), "--base", base, "-o", str(output)]
            if not auto:
                args.extend(["--server-path", "--format", "markdown"])
            with subprocess.Popen(args) as proc:
                try:
                    assert backend.entered.wait(4)
                    time.sleep(1.5)
                    assert request(base, "/v1/metrics")[1]["job_lease"]["renewed_total"] >= 2
                    backend.release.set()
                    assert proc.wait(timeout=6) == 0
                finally:
                    backend.release.set()
                    if proc.poll() is None:
                        proc.kill()
            assert "done" in output.read_text()
            if auto:
                assert json.loads(output.read_text())["pages"][0]["blocks"][0]["text"] == "done"
            assert request(base, "/v1/metrics")[1]["job_lease"]["active"] == 0


def run_leases(binary, handler):
    with ThreadingHTTPServer(("127.0.0.1", 0), handler) as backend:
        backend.lock = threading.Lock()
        backend.entered, backend.release = threading.Event(), threading.Event()
        backend.calls = 0
        threading.Thread(target=backend.serve_forever, daemon=True).start()
        try:
            with tempfile.TemporaryDirectory() as folder:
                run(binary, backend, Path(folder))
        finally:
            backend.release.set()
            backend.shutdown()
    print("PASS: lease expiry, automatic polling, explicit heartbeat, cleanup and client downloads")


if __name__ == "__main__":
    from server_cancellation_integration import SlowBackend
    run_leases(str(Path(sys.argv[1]).resolve()), SlowBackend)
