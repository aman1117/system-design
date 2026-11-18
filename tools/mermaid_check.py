"""
Mermaid check: parse every ```mermaid block in the repo with the real Mermaid parser (the
library GitHub uses to render them), so a diagram can never silently show up as an error box.

Needs Node.js. Downloads a pinned mermaid.min.js once into tools/.cache/ (gitignored).
CI runs this in its own job (see .github/workflows/checks.yml); it is not part of
run_checks.py because the module checks need only Python.

Run:
    python tools/mermaid_check.py
"""
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VERSION = "11.17.2"
URL = f"https://cdn.jsdelivr.net/npm/mermaid@{VERSION}/dist/mermaid.min.js"
CACHE = os.path.join(ROOT, "tools", ".cache")
BUNDLE = os.path.join(CACHE, f"mermaid-{VERSION}.min.js")
SKIP_DIRS = {".git", ".venv", "venv", "__pycache__", "out", "node_modules", "mine", ".cache"}


def extract_blocks():
    blocks = []
    for dirpath, dirnames, files in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for f in sorted(files):
            if not f.endswith(".md"):
                continue
            path = os.path.join(dirpath, f)
            with open(path, encoding="utf-8") as fh:
                lines = fh.read().splitlines()
            i = 0
            while i < len(lines):
                if lines[i].strip() == "```mermaid":
                    start, buf = i + 2, []
                    i += 1
                    while i < len(lines) and lines[i].strip() != "```":
                        buf.append(lines[i])
                        i += 1
                    blocks.append({"file": os.path.relpath(path, ROOT).replace(os.sep, "/"),
                                   "line": start, "code": "\n".join(buf)})
                i += 1
    return blocks


def main():
    t0 = time.time()
    if shutil.which("node") is None:
        print("node not found: install Node.js to run the Mermaid check")
        return False
    if not os.path.exists(BUNDLE):
        os.makedirs(CACHE, exist_ok=True)
        print(f"downloading mermaid {VERSION} ...")
        urllib.request.urlretrieve(URL, BUNDLE)
    blocks = extract_blocks()
    jf = os.path.join(CACHE, "blocks.json")
    with open(jf, "w", encoding="utf-8") as fh:
        json.dump(blocks, fh)
    proc = subprocess.run(["node", os.path.join(ROOT, "tools", "mermaid_parse.js"), BUNDLE, jf],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          encoding="utf-8", errors="replace")
    try:
        res = json.loads(proc.stdout.strip().splitlines()[-1])
    except (IndexError, ValueError):
        print("parser did not run:", proc.stderr[-2000:])
        return False
    files = len({b["file"] for b in blocks})
    print(f"  {'OK  ' if not res['errs'] else 'FAIL'} {res['n']} Mermaid diagrams in {files} "
          f"files parsed with mermaid {VERSION}  ({len(res['errs'])} errors)")
    for e in res["errs"]:
        print(f"    - {e['file']}:{e['line']}: " + e["err"].replace("\n", " | ")[:300])
    ok = not res["errs"] and res["n"] > 0
    print(f"\n1 check in {time.time() - t0:.1f} s")
    print("Mermaid check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
