"""
Build case_studies/README.md: an index of every real-world case study in the repo.

Each concept module's README has a "Case studies" section of `### <Company/System>: <what>`
entries, each ending with a "**Lesson for your interviews:**" line. This script collects them
(module by module and company by company) and lists the sections of case_studies/postmortems.md
and case_studies/architectures.md, so the index never drifts from the modules.

Run (after editing any module's case studies):
    python tools/build_case_index.py
"""
import os
import re
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODULES = ["estimation", "networking", "api_design",
           "storage_engines", "databases", "caching", "partitioning", "replication", "consensus",
           "messaging", "stream_processing",
           "reliability", "observability", "security",
           "probabilistic", "search_geo", "blob_storage",
           "architecture", "principal"]
TITLES = {"estimation": "Estimation", "networking": "Networking", "api_design": "API design",
          "storage_engines": "Storage engines", "databases": "Databases", "caching": "Caching",
          "partitioning": "Partitioning", "replication": "Replication", "consensus": "Consensus",
          "messaging": "Messaging", "stream_processing": "Stream processing",
          "reliability": "Reliability", "observability": "Observability", "security": "Security",
          "probabilistic": "Probabilistic data structures", "search_geo": "Search and geo",
          "blob_storage": "Blob storage", "architecture": "Architecture",
          "principal": "Principal"}


def anchor(heading, seen):
    """GitHub's heading slug: lowercase, drop punctuation, spaces to hyphens, dedupe."""
    slug = re.sub(r"[^\w\- ]", "", heading.strip().lower()).replace(" ", "-")
    n = seen[slug]
    seen[slug] += 1
    return slug if n == 0 else f"{slug}-{n}"


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def strip_md(text):
    text = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", text)
    return re.sub(r"\s+", " ", text.replace("**", "")).strip()


def module_case_studies(module):
    path = os.path.join(ROOT, module, "README.md")
    if not os.path.exists(path):
        return []
    text = read(path)
    seen, out, in_cases, current = defaultdict(int), [], False, None
    lines = text.splitlines()
    in_fence = False
    for i, line in enumerate(lines):
        if line.strip().startswith("```"):
            in_fence = not in_fence
        if in_fence:
            continue
        if line.startswith("#"):
            heading = line.lstrip("#").strip()
            slug = anchor(heading, seen)
            if line.startswith("## "):
                in_cases = "case studies" in heading.lower()
            elif line.startswith("### ") and in_cases:
                current = {"title": heading, "anchor": slug, "lesson": ""}
                out.append(current)
            continue
        if in_cases and current is not None and "**Lesson for your interviews" in line:
            buf = [re.sub(r"^.*?\*\*Lesson for your interviews[^*]*\*\*[:.]?", "", line)]
            j = i + 1
            while (j < len(lines) and lines[j].strip()
                   and not lines[j].lstrip().startswith(("- ", "**", "#"))):
                buf.append(lines[j])
                j += 1
            current["lesson"] = strip_md(" ".join(buf)).lstrip(" -–—:.").strip()
    return out


def file_sections(rel):
    path = os.path.join(ROOT, rel)
    if not os.path.exists(path):
        return []
    seen, out, in_fence = defaultdict(int), [], False
    for line in read(path).splitlines():
        if line.strip().startswith("```"):
            in_fence = not in_fence
        if in_fence or not line.startswith("#"):
            continue
        heading = line.lstrip("#").strip()
        slug = anchor(heading, seen)
        if line.startswith("## ") and re.match(r"\d+\. ", heading):
            out.append((heading, slug))
    return out


ALIASES = {"aws": "Amazon / AWS", "amazon": "Amazon / AWS", "facebook": "Meta (Facebook)",
           "meta": "Meta (Facebook)", "postgresql": "PostgreSQL", "apache": None, "basho": "Riak",
           "datadog": "Datadog", "vitess": "YouTube / Vitess", "etcd": "etcd / Kubernetes",
           "google's": "Google", "flexcoin": "Flexcoin / Poloniex", "metastable": "Research",
           "security": "Industry-wide", "bitcoin": "Bitcoin", "knight": "Knight Capital",
           "stack": "Stack Overflow", "foursquare's": "Foursquare"}


def company(title):
    head = re.sub(r"^\d+(\.\d+)*\s+", "", title)
    head = re.sub(r"^(Outage|Postmortem|Breach|Incident|Supply chain):\s*", "", head)
    head = re.sub(r"^the\s+", "", head, flags=re.I)
    for name, group in GROUPS:
        if re.search(name, head):
            return group
    words = re.findall(r"[\w'.-]+", head)
    first = words[0] if words else head
    key = first.lower()
    if key in ALIASES:
        return ALIASES[key] or (words[1] if len(words) > 1 else first)
    return first


GROUPS = [(r"Cloudbleed|Cloudflare", "Cloudflare"), (r"Certificate Transparency", "Google"),
          (r"xz utils", "Open source (xz utils)"), (r"Metastable failures", "Research (HotOS 2021)"),
          (r"Capital One", "Capital One"), (r"Equifax", "Equifax")]


def main():
    per_module = {m: module_case_studies(m) for m in MODULES}
    total = sum(len(v) for v in per_module.values())
    pm = file_sections("case_studies/postmortems.md")
    arch = file_sections("case_studies/architectures.md")

    out = ["# Case studies: real systems, real outages",
           "",
           "Every concept in this repo is tied to how real companies built or broke it. This page "
           f"indexes all **{total} case studies** from the {len(MODULES)} modules, plus two "
           "long-form collections:",
           "",
           f"- [`postmortems.md`](postmortems.md): {len(pm)} famous public outages, analysed "
           "(timeline, root cause, why it got worse, what changed, the concept, the lesson).",
           f"- [`architectures.md`](architectures.md): {len(arch)} real architectures end to end, "
           "showing how the mechanisms from the modules combine into whole systems.",
           "",
           "> Generated by `python tools/build_case_index.py` from the modules' \"Case studies\" "
           "sections. Edit the module, then re-run the script; don't edit this file by hand.",
           "",
           "## How to use case studies in an interview",
           "",
           "Interviewers at staff level and above listen for *grounded* judgement: you know how a "
           "mechanism behaves in production, not just its name. Use a case study in one sentence, "
           "at the moment it supports a decision, then return to your design:",
           "",
           "- **Justify a choice:** \"I'd use leases on cache fills; Facebook's memcache paper "
           "shows the stale-set race is real at scale.\"",
           "- **Name a failure mode:** \"Retries need a budget; AWS's December 2021 outage was "
           "made worse by retry storms on an internal network.\"",
           "- **Show the evolution path:** \"Start with one Postgres and shard later on a tenant "
           "key, the way Notion and Figma did when a single primary ran out of headroom.\"",
           "",
           "Don't narrate the story; state the lesson. Each entry below gives you the lesson line.",
           "",
           "## Contents",
           ""]
    for m in MODULES:
        out.append(f"- [{TITLES[m]}](#{anchor(TITLES[m], defaultdict(int))}) "
                   f"({len(per_module[m])})")
    if pm:
        out.append("- [Postmortems](#postmortems)")
    if arch:
        out.append("- [Architectures](#architectures)")
    out.append("- [By company](#by-company)")
    out.append("")

    for m in MODULES:
        out += [f"## {TITLES[m]}", "", f"From [`{m}/`](../{m}/):", "",
                "| Case study | Lesson for your interviews |", "|---|---|"]
        for cs in per_module[m]:
            lesson = cs["lesson"].replace("|", "\\|") or "(see the module)"
            out.append(f"| [{cs['title']}](../{m}/README.md#{cs['anchor']}) | {lesson} |")
        out.append("")

    if pm:
        out += ["## Postmortems", "", "Full analyses in [`postmortems.md`](postmortems.md):", ""]
        out += [f"- [{h}](postmortems.md#{a})" for h, a in pm]
        out.append("")
    if arch:
        out += ["## Architectures", "", "End-to-end walkthroughs in "
                "[`architectures.md`](architectures.md):", ""]
        out += [f"- [{h}](architectures.md#{a})" for h, a in arch]
        out.append("")

    by_company = defaultdict(list)
    for m in MODULES:
        for cs in per_module[m]:
            by_company[company(cs["title"])].append((m, cs))
    out += ["## By company", "",
            "The same company often appears in several modules: read them together to see one "
            "system from several angles.", "",
            "| Company / system | Case studies |", "|---|---|"]
    for name in sorted(by_company, key=lambda s: (-len(by_company[s]), s.lower())):
        links = "; ".join(f"[{TITLES[m]}](../{m}/README.md#{cs['anchor']})"
                          for m, cs in by_company[name])
        out.append(f"| {name} | {links} |")
    out.append("")

    os.makedirs(os.path.join(ROOT, "case_studies"), exist_ok=True)
    with open(os.path.join(ROOT, "case_studies", "README.md"), "w", encoding="utf-8",
              newline="\n") as f:
        f.write("\n".join(out))
    print(f"wrote case_studies/README.md: {total} module case studies, {len(pm)} postmortems, "
          f"{len(arch)} architectures, {len(by_company)} companies")


if __name__ == "__main__":
    main()
