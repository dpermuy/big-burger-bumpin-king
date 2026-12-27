#!/usr/bin/env python3
"""Generates the static progress dashboard from live repo state.

Reads host/kernel_imports.txt, host/kernel_impl.cpp, host/kernel_stubs.cpp,
private/ppc/*.cpp, git history, and the phase3 findings log, then writes a
self-contained HTML dashboard to site/index.html. private/ppc never exists in
CI, so a local run also saves its numbers to docs/recomp_stats.json, which is
committed and used there. Run by
.github/workflows/progress-dashboard.yml on every push to the default
branch; safe to run locally too (no side effects outside site/).
"""

import html
import json
import re
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = ROOT / "site"

FINDINGS_LOG = ROOT / "docs/superpowers/specs/phase3-past-loading-screen-investigation.txt"

STATS_FILE = ROOT / "docs/recomp_stats.json"

# Boot-progress milestones, in order, each with the finding that established it
# (None: not reached yet). Edit this list as the investigation reaches new stages.
MILESTONES = [
    ("Guest memory\nimage loaded", 1),
    ("Disc I/O +\nAPC delivery", 11),
    ("Loading-screen\nassets", 12),
    ("First draws\nrendered", 143),
    ("All boot\npackages loaded", 193),
    ("Intro videos\ndecoded", 195),
    ("Press Start\nvideo reached", 195),
    ("Video draws\nsubmitted", 204),
    ("Title screen\nvisible", 205),
    ("Menus\nwork", 209),
    ("First match\nplayed", 209),
    ("Sound", None),
]

PREFIX_RE = re.compile(r"^(Nt|Ke|Rtl|Mm|Ex|Xam|Vd|Xex2|Xex|NetDll|X|Dbg|Hal|Obj|Io|__)")


def run(cmd):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, check=True).stdout


def categorize(name):
    m = PREFIX_RE.match(name)
    if not m:
        return "other"
    p = m.group(1)
    return "CRT/other" if p == "__" else p


def extract_impl_names(path, macro_prefix="PPC_FUNC"):
    text = path.read_text()
    return set(re.findall(rf"{macro_prefix}\(__imp__([A-Za-z0-9_]+)\)", text))


def kernel_coverage():
    real = extract_impl_names(ROOT / "host/kernel_impl.cpp")
    stub = extract_impl_names(ROOT / "host/kernel_stubs.cpp")

    groups = defaultdict(lambda: [0, 0])
    for n in real:
        groups[categorize(n)][0] += 1
    for n in stub:
        groups[categorize(n)][1] += 1

    # Roll anything under 4 total into "misc" for a scannable chart.
    rows = []
    misc = [0, 0]
    for name, (r, s) in groups.items():
        if r + s < 4:
            misc[0] += r
            misc[1] += s
        else:
            rows.append((name, r, s))
    if misc[0] + misc[1] > 0:
        rows.append(("misc", misc[0], misc[1]))

    rows.sort(key=lambda row: -(row[1] + row[2]))
    return rows, len(real), len(real) + len(stub)


def function_stats():
    ppc_dir = ROOT / "private/ppc"
    sources = sorted(ppc_dir.glob("ppc_recomp.*.cpp")) if ppc_dir.exists() else []
    if sources:
        texts = [f.read_text(errors="ignore") for f in sources]
        stats = {
            "functions": sum(t.count("PPC_FUNC_IMPL(__imp__sub_") for t in texts),
            "lines": sum(t.count("\n") for t in texts),
        }
        STATS_FILE.write_text(json.dumps(stats, indent=2) + "\n")
    elif STATS_FILE.exists():
        stats = json.loads(STATS_FILE.read_text())
    else:
        return None, None
    return stats["functions"], stats["lines"]


def git_stats():
    count = int(run(["git", "log", "--oneline"]).count("\n"))
    dates = run(["git", "log", "--format=%ad", "--date=short"]).splitlines()
    first, last = (dates[-1], dates[0]) if dates else ("?", "?")
    return count, first, last


def parse_findings():
    if not FINDINGS_LOG.exists():
        return []
    text = FINDINGS_LOG.read_text()
    # Two header styles, both at the start of a paragraph and both able to wrap:
    #   "--- Finding 5: title ---"             (up to Finding 114)
    #   "Finding 130: title. First sentence"   (after it; the title is the first sentence)
    headers = list(re.finditer(r"(?:\A|\n)[ \t]*\n(--- )?Finding (\d+): ", text))
    findings = {}
    for i, m in enumerate(headers):
        num = int(m.group(2))
        end = headers[i + 1].start() if i + 1 < len(headers) else len(text)
        chunk = re.sub(r"\s+", " ", text[m.end():end]).strip()
        title, _, body = chunk.partition(" ---" if m.group(1) else ". ")
        title = title.strip().rstrip(".")
        if num in findings or not title:
            continue
        summary = body.strip().split(". ")[0].strip()
        if len(summary) > 220:
            summary = summary[:220].rsplit(" ", 1)[0] + "…"
        elif summary and summary[-1] not in ".:":
            summary += "."
        findings[num] = {
            "num": num,
            "title": html.escape(title[:1].upper() + title[1:]),
            "summary": html.escape(summary),
        }

    # A changed header style once froze the page at Finding 114 for months
    # without any error. Fail instead.
    newest = max(map(int, re.findall(r"^(?:--- )?Finding (\d+): ", text, re.MULTILINE)), default=0)
    if newest not in findings:
        sys.exit(f"Finding {newest} is in the log but its header was not parsed")
    return [findings[n] for n in sorted(findings)]


def render_kpi(value, label):
    return f'''<div class="kpi">
      <div class="kpi-value">{value}</div>
      <div class="kpi-label">{label}</div>
    </div>'''


def render_coverage_row(name, real, total, head=False):
    if head:
        return ""
    pct = round(100 * real / total) if total else 0
    return (f'<div class="cov-row"><div class="cov-name">{name}</div>'
            f'<div class="cov-bar-track"><div class="cov-bar-fill" style="width:{pct}%"></div></div>'
            f'<div class="cov-count"><b>{real}</b> / {total}</div></div>')


def render_finding(f):
    pivotal = "PIVOTAL" in f["title"].upper() or f["title"].startswith("Root cause") or "ROOT MECHANISM" in f["title"].upper()
    cls = "finding pivotal" if pivotal else "finding"
    tag = '<span class="f-tag">pivotal</span>' if pivotal else ""
    return (f'<div class="{cls}"><div class="f-num">{f["num"]:02d}</div>'
            f'<div><p class="f-title">{f["title"]}{tag}</p>'
            f'<p class="f-desc">{f["summary"]}</p></div></div>')


def render_milestones(findings):
    seen = {f["num"] for f in findings}
    current_idx = max((i for i, (_, finding) in enumerate(MILESTONES) if finding in seen), default=0)
    total = len(MILESTONES)
    fill_pct = round(100 * (current_idx + 0.5) / total)
    stops_html = []
    for i, (label, _) in enumerate(MILESTONES):
        left = round(100 * (i + 0.5) / total)
        state = "done" if i < current_idx else ("current" if i == current_idx else "")
        stops_html.append(
            f'<div class="stop {state}" style="left:{left}%">'
            f'<div class="stop-dot"></div><div class="stop-label">{label}</div></div>'
        )
    return fill_pct, "\n".join(stops_html), current_idx


def main():
    coverage_rows, real_total, all_total = kernel_coverage()
    func_count, line_count = function_stats()
    commit_count, first_date, last_date = git_stats()
    findings = parse_findings()
    fill_pct, stops_html, current_idx = render_milestones(findings)

    kpis = "\n".join([
        render_kpi(f"{func_count:,}" if func_count is not None else "N/A", "Game functions recompiled"),
        render_kpi(f'{real_total}<small>&nbsp;/&nbsp;{all_total}</small>', "Kernel imports, real vs. stub"),
        render_kpi(str(len(findings)), "Findings this investigation"),
        render_kpi(f"{line_count / 1_000_000:.1f}M" if line_count is not None else "N/A", "Lines of generated C++"),
        render_kpi(f"{commit_count}", f"Commits / {first_date} → {last_date}"),
    ])

    coverage_html = "\n".join(render_coverage_row(name, r, r + s) for name, r, s in coverage_rows)

    findings_html = "\n".join(render_finding(f) for f in reversed(findings)) if findings else "<p style=\"padding:16px\">No findings logged yet.</p>"

    current_blocker = ""
    if findings:
        latest = findings[-1]
        current_blocker = f'<b>Latest —</b> Finding {latest["num"]}: {latest["title"]}. {latest["summary"]}'

    template = (ROOT / "tools/dashboard_template.html").read_text()
    html = (template
            .replace("{{KPIS}}", kpis)
            .replace("{{COVERAGE_ROWS}}", coverage_html)
            .replace("{{FINDINGS}}", findings_html)
            .replace("{{MILESTONE_FILL}}", str(fill_pct))
            .replace("{{MILESTONE_STOPS}}", stops_html)
            .replace("{{CURRENT_BLOCKER}}", current_blocker)
            .replace("{{GENERATED_DATE}}", last_date))

    OUT_DIR.mkdir(exist_ok=True)
    (OUT_DIR / "index.html").write_text(html)
    print(f"Wrote {OUT_DIR / 'index.html'} "
          f"({func_count} functions, {real_total}/{all_total} kernel imports, "
          f"{len(findings)} findings, {commit_count} commits)")


if __name__ == "__main__":
    sys.exit(main())
