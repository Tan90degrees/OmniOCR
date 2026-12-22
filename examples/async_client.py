"""Submit one OmniOCR job, maintain its lease and stream the result to disk."""
import argparse
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode
from urllib.request import Request, urlopen


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", help="local file, or absolute server path with --server-path")
    parser.add_argument("--server-path", action="store_true")
    parser.add_argument("--base", default="http://127.0.0.1:8080")
    parser.add_argument("--format", choices=["json", "markdown"], default="json")
    parser.add_argument("-o", "--output", type=Path)
    args = parser.parse_args()
    output = args.output or Path("result.md" if args.format == "markdown" else "result.json")
    headers = {}
    if os.getenv("OCR_API_KEY"):
        headers["Authorization"] = "Bearer " + os.environ["OCR_API_KEY"]

    def api(path, data=None, timeout=30, **extra):
        req = Request(args.base.rstrip("/") + path, data=data, headers={**headers, **extra})
        with urlopen(req, timeout=timeout) as response:
            return json.load(response)

    # Submit only once: retrying after a lost 202 could start duplicate jobs.
    if args.server_path:
        job = api("/v1/jobs", json.dumps({"path": args.file}).encode(),
                  **{"Content-Type": "application/json"})
    else:
        path = Path(args.file)
        with path.open("rb") as stream:
            job = api("/v1/jobs/upload?" + urlencode({"extension": path.suffix}), stream,
                      timeout=120, **{"Content-Type": "application/octet-stream",
                                      "Content-Length": str(os.fstat(stream.fileno()).st_size)})
    route = "/v1/jobs/" + job["id"]
    print("job:", job["id"], flush=True)
    lease = job.get("job_lease", {})
    ttl = lease.get("timeout_seconds", 60)
    interval = min(2, ttl / 3)
    explicit = not lease.get("renew_on_poll", True)
    last_ok = time.monotonic()
    previous = None
    try:
        while True:
            try:
                if explicit:
                    try:
                        state = api(route + "/renew", b"", timeout=min(10, ttl / 3))
                    except HTTPError as e:
                        if e.code != 409:
                            raise
                        state = api(route)  # finished between heartbeats
                else:
                    state = api(route, timeout=min(10, ttl / 3))
            except (URLError, TimeoutError, ConnectionError) as e:
                if isinstance(e, HTTPError) and e.code not in (429, 502, 503, 504):
                    raise
                if time.monotonic() - last_ok >= ttl:
                    raise
                time.sleep(min(.5, interval))
                continue
            last_ok = time.monotonic()
            progress = state["status"], state["pages_completed"]
            if progress != previous:
                print(*progress, "pages completed", flush=True)
                previous = progress
            if state["status"] == "succeeded":
                break
            if state["status"] in ("failed", "cancelled"):
                raise SystemExit(state["error"] or state["status"])
            time.sleep(interval)
    except KeyboardInterrupt:
        try:
            print("cancel:", api(route + "/cancel", b"", timeout=5)["status"])
        except OSError as e:
            print("Could not confirm cancellation:", e, file=sys.stderr)
        return 130

    req = Request(args.base.rstrip("/") + route + "/result?format=" + args.format, headers=headers)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as folder:
        tmp = Path(folder) / "result"
        with urlopen(req, timeout=60) as response, tmp.open("wb") as out:
            shutil.copyfileobj(response, out)
        tmp.replace(output)
    print("saved:", output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
