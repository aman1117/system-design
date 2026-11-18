"""
Run every module's correctness check in learning order, then the docs check, and print a
summary. This is what CI runs on every push.

A module's checks are every `*_check.py` in its folder. Each check exits non-zero on failure.
The docs check (`tools/docs_check.py`) verifies links, images, required sections and answers.

Run:
    python run_checks.py                         all modules + docs
    python run_checks.py caching consensus       just these
    python run_checks.py docs                    only the docs check
"""
import glob
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))

MODULES = ["estimation", "networking", "api_design",
           "storage_engines", "databases", "caching", "partitioning", "replication", "consensus",
           "messaging", "stream_processing",
           "reliability", "observability", "security",
           "probabilistic", "search_geo", "blob_storage",
           "architecture", "principal"]


def find_checks(module):
    if module == "docs":
        return [os.path.join(HERE, "tools", "docs_check.py")]
    return sorted(glob.glob(os.path.join(HERE, module, "*_check.py")))


def main():
    wanted = sys.argv[1:] or MODULES + ["docs"]
    unknown = [m for m in wanted if m not in MODULES + ["docs"]]
    if unknown:
        sys.exit(f"unknown module(s): {', '.join(unknown)}; choose from "
                 f"{', '.join(MODULES + ['docs'])}")
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    results = []
    for module in wanted:
        checks = find_checks(module)
        if not checks:
            results.append((module, "-", "MISSING", 0.0))
            print(f"{module:18s} {'-':40s} MISSING", flush=True)
            continue
        for check in checks:
            start = time.time()
            proc = subprocess.run([sys.executable, check], cwd=HERE, env=env,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                  encoding="utf-8", errors="replace")
            took = time.time() - start
            status = "PASSED" if proc.returncode == 0 else "FAILED"
            if proc.returncode != 0:
                print(proc.stdout)
            name = os.path.relpath(check, HERE)
            results.append((module, name, status, took))
            print(f"{module:18s} {name:40s} {status}  ({took:.1f} s)", flush=True)

    failed = [r for r in results if r[2] != "PASSED"]
    print(f"\n{len(results) - len(failed)}/{len(results)} checks passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
