"""
Docs check: the repo's markdown is learning material, so broken links, missing answers or a
half-written section are bugs. This script checks every markdown file (or just the folders you
name) for:

  1. relative links and images that resolve to existing files (anchors stripped)
  2. balanced ``` fences and <details> blocks, no placeholders (TODO, TBD, FIXME, lorem)
  3. Mermaid labels with unquoted parentheses/braces (they break GitHub's renderer)
  4. concept-module READMEs: required sections, >= 25 answered interview questions,
     >= 5 case studies with sources, >= 8 exercises, >= 5 figures, no orphan images,
     sequential section numbers
  5. interview design docs: sections 0-15, >= 8 answered follow-ups, >= 2 Mermaid diagrams

Run:
    python tools/docs_check.py                    whole repo
    python tools/docs_check.py caching interviews just these folders
"""
import os
import re
import sys
import time
from urllib.parse import unquote

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODULES = ["estimation", "networking", "api_design",
           "storage_engines", "databases", "caching", "partitioning", "replication", "consensus",
           "messaging", "stream_processing",
           "reliability", "observability", "security",
           "probabilistic", "search_geo", "blob_storage",
           "architecture", "principal"]
SKIP_DIRS = {".git", ".venv", "venv", "__pycache__", "out", "node_modules", "mine"}
PLACEHOLDER = re.compile(r"\b(TODO|TBD|FIXME|lorem ipsum)\b", re.IGNORECASE)
LINK = re.compile(r"!?\[(?:[^\[\]]|\[[^\]]*\])*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
IMG_TAG = re.compile(r"<img[^>]+src=\"([^\"]+)\"")
MERMAID_SQUARE = re.compile(r"(?<![\[(])\[(?![\[\"(/\\])([^\]\"]*)\]")

RESULTS = []
PROBLEMS = []
CASE_LABELS = ["Context", "Problem", r"What [^*]{0,30}?(?:did|happened)[^*]{0,50}?", r"Trade-off[^*]{0,30}?",
               "Lesson for your interviews", "Source"]


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def problem(path, msg):
    PROBLEMS.append(f"{os.path.relpath(path, ROOT)}: {msg}")


def md_files(folders):
    for folder in folders:
        base = os.path.join(ROOT, folder)
        if os.path.isfile(base):
            yield base
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
            if folder == "." and os.path.abspath(dirpath) != ROOT:
                pass
            for f in filenames:
                if f.endswith(".md"):
                    yield os.path.join(dirpath, f)


def strip_code(text):
    """Return (prose_lines, fences_balanced, mermaid_blocks) with fenced code removed."""
    prose, mermaid, in_fence, fence_lang, block = [], [], False, "", []
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("```"):
            if not in_fence:
                in_fence, fence_lang, block = True, s[3:].strip(), []
            else:
                if fence_lang == "mermaid":
                    mermaid.append(block)
                in_fence = False
            prose.append("")
            continue
        if in_fence:
            block.append(line)
            prose.append("")
        else:
            prose.append(re.sub(r"`[^`]*`", "", line))
    return prose, not in_fence, mermaid


SLUGS = {}


def heading_slugs(path):
    """GitHub-style anchors of every heading in a markdown file (outside code fences)."""
    if path not in SLUGS:
        seen, out, in_fence = {}, set(), False
        with open(path, encoding="utf-8") as f:
            for line in f:
                if line.strip().startswith("```"):
                    in_fence = not in_fence
                m = None if in_fence else re.match(r"^#{1,6}\s+(.*?)\s*#*\s*$", line)
                if m:
                    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", m.group(1))
                    slug = re.sub(r"[^\w\- ]", "", text.strip().lower()).replace(" ", "-")
                    n = seen.get(slug, 0)
                    seen[slug] = n + 1
                    out.add(slug if n == 0 else f"{slug}-{n}")
                for a in re.findall(r"<a\s+(?:name|id)=\"([^\"]+)\"", line):
                    out.add(a.lower())
        SLUGS[path] = out
    return SLUGS[path]


TEX_CMD = re.compile(r"\\(times|text|approx|frac|cdot|le|ge|sqrt|lceil|rceil|lfloor|rfloor)\b")


def check_math(path, text):
    """Each paragraph (or table row) must have balanced $...$ and no LaTeX outside it.
    Catches '$300' eaten by a shell as a variable; write a literal dollar as '\\$'."""
    in_fence, para, start = False, [], 0

    def flush():
        s = re.sub(r"`[^`]*`", "", " ".join(para)).replace("\\$", "")
        outside = re.sub(r"\$[^$]*\$", "", s)
        if s.count("$") % 2 or TEX_CMD.search(outside):
            problem(path, f"line {start}: unbalanced $ or LaTeX outside math "
                          f"(escape a literal dollar as \\$): {s.strip()[:60]!r}")

    for i, line in enumerate(text.splitlines(), 1):
        if line.strip().startswith("```"):
            in_fence = not in_fence
            if para:
                flush()
            para = []
            continue
        if in_fence:
            continue
        if not line.strip() or line.lstrip().startswith("|"):
            if para:
                flush()
            para = []
            if line.lstrip().startswith("|"):
                para, start = [line], i
                flush()
                para = []
            continue
        if not para:
            start = i
        para.append(line)
    if para:
        flush()


def check_generic(path, text):
    for i, line in enumerate(text.splitlines(), 1):
        bad = re.search(r"[\x00-\x1f]", line)
        if bad:
            problem(path, f"line {i}: control character {hex(ord(bad.group(0)))} "
                          f"(a non-raw Python string?): {line.strip()[:50]!r}")
    check_math(path, text)
    prose, balanced, mermaid = strip_code(text)
    if not balanced:
        problem(path, "unbalanced ``` fence")
    opens, closes = text.count("<details>"), text.count("</details>")
    if opens != closes:
        problem(path, f"<details> {opens} vs </details> {closes}")
    is_template = "_template" in path or os.sep + "templates" + os.sep in path
    for i, line in enumerate(prose, 1):
        if not is_template and PLACEHOLDER.search(line):
            problem(path, f"line {i}: placeholder '{PLACEHOLDER.search(line).group(0)}'")
        targets = LINK.findall(line) + IMG_TAG.findall(line)
        for t in targets:
            if re.match(r"^(https?:|mailto:)", t):
                continue
            rel = unquote(t.split("#")[0])
            full = os.path.normpath(os.path.join(os.path.dirname(path), rel)) if rel else path
            if not os.path.exists(full):
                problem(path, f"line {i}: broken link -> {t}")
                continue
            if "#" in t and full.endswith(".md"):
                frag = unquote(t.split("#", 1)[1]).lower()
                if frag and frag not in heading_slugs(full):
                    problem(path, f"line {i}: broken anchor -> {t}")
    for block in mermaid:
        for line in block:
            if line.strip().startswith("%%"):
                continue
            for label in MERMAID_SQUARE.findall(line):
                if re.search(r"[(){}]", label):
                    problem(path, f"mermaid: quote this label: [{label}]")
    return prose, mermaid


def sections(text):
    """Map '## ' heading text -> body (until the next '## ')."""
    out, current, buf = {}, None, []
    for line in text.splitlines():
        if line.startswith("## "):
            if current is not None:
                out[current] = "\n".join(buf)
            current, buf = line[3:].strip(), []
        else:
            buf.append(line)
    if current is not None:
        out[current] = "\n".join(buf)
    return out


def find(secs, word):
    for k, v in secs.items():
        if word.lower() in k.lower():
            return k, v
    return None, None


def check_module_readme(module, path, text):
    secs = sections(text)
    need = ["Files", "Case studies", "Principal-level lens", "Interview check", "Exercises",
            "Resources"]
    for word in need:
        if find(secs, word)[0] is None:
            problem(path, f"missing section containing '{word}'")
    if "### Suggested order" not in text:
        problem(path, "missing '### Suggested order'")
    _, iq = find(secs, "Interview check")
    if iq is not None and iq.count("<details>") < 25:
        problem(path, f"interview check has {iq.count('<details>')} answers (< 25)")
    if iq is not None:
        questions = re.findall(r"^\d+\. (.*)$", iq, re.M)
        untagged = [q[:50] for q in questions if not re.match(r"\[(Senior|Staff|Principal)\] ", q)]
        if untagged:
            problem(path, f"{len(untagged)} interview questions without a [Senior]/[Staff]/"
                          f"[Principal] tag, e.g. '{untagged[0]}'")
        answers = re.findall(r"<details>(.*?)</details>", iq, re.S)
        no_follow = sum(1 for a in answers if "**Follow-up:**" not in a)
        if no_follow:
            problem(path, f"{no_follow} interview answers without a '**Follow-up:**' probe")
    _, cs = find(secs, "Case studies")
    if cs is not None:
        n = len(re.findall(r"^### ", cs, re.M))
        src = len(re.findall(r"\*\*Source", cs))
        if n < 5:
            problem(path, f"only {n} case studies (< 5)")
        if src < n:
            problem(path, f"{n} case studies but {src} '**Source**' labels")
        for block in re.split(r"^### ", cs, flags=re.M)[1:]:
            title = block.splitlines()[0][:50]
            for label in CASE_LABELS:
                if not re.search(r"\*\*" + label + r":\*\*", block):
                    problem(path, f"case study '{title}' lacks a '**{label}:**' label")
    _, ex = find(secs, "Exercises")
    if ex is not None:
        n = len(re.findall(r"^\d+\. ", ex, re.M))
        if n < 8:
            problem(path, f"only {n} exercises (< 8)")
    nums = [int(m) for m in re.findall(r"^## (\d+)\. ", text, re.M)]
    if nums and nums != list(range(1, len(nums) + 1)):
        problem(path, f"section numbers not sequential: {nums}")
    img_dir = os.path.join(ROOT, module, "images")
    referenced = set(re.findall(r"images/([\w\-.]+\.png)", text))
    on_disk = set(os.listdir(img_dir)) if os.path.isdir(img_dir) else set()
    if len(referenced) < 5:
        problem(path, f"only {len(referenced)} figures referenced (< 5)")
    for orphan in sorted(on_disk - referenced):
        problem(path, f"image not referenced in README: images/{orphan}")
    if text.count("```mermaid") < 2:
        problem(path, f"only {text.count('```mermaid')} Mermaid diagrams (< 2)")
    for word in ("**What to look at:**",):
        if text.count(word) < len(referenced):
            problem(path, f"{len(referenced)} figures but {text.count(word)} '{word}' paragraphs")


def check_interview(path, text):
    nums = [int(m) for m in re.findall(r"^## (\d+)\. ", text, re.M)]
    if nums != list(range(0, 16)):
        problem(path, f"interview sections should be 0..15, got {nums}")
    secs = sections(text)
    _, fu = find(secs, "Follow-up")
    if fu is None or fu.count("<details>") < 8:
        problem(path, "fewer than 8 answered follow-up questions")
    if text.count("```mermaid") < 2:
        problem(path, "fewer than 2 Mermaid diagrams")
    if "**Asked at:**" not in text:
        problem(path, "missing '**Asked at:**' header block")


def main():
    t0 = time.time()
    folders = sys.argv[1:] or ["."]
    files = sorted(set(md_files(folders)))
    print(f"\n1. Generic checks on {len(files)} markdown files")
    for path in files:
        with open(path, encoding="utf-8") as f:
            text = f.read()
        before = len(PROBLEMS)
        check_generic(path, text)
        rel = os.path.relpath(path, ROOT).replace(os.sep, "/")
        parts = rel.split("/")
        if len(parts) == 2 and parts[0] in MODULES and parts[1] == "README.md":
            check_module_readme(parts[0], path, text)
        if len(parts) == 2 and parts[0] == "interviews" and re.match(r"\d\d-", parts[1]):
            check_interview(path, text)
        new = PROBLEMS[before:]
        report(rel, not new, f"{len(new)} problem(s)" if new else "")
    for p in PROBLEMS:
        print("    -", p)
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Docs check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
