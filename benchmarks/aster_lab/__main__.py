"""Command line: run | validate | report | docs. See docs/benchmarks/."""

import argparse
import datetime
import hashlib
import json
import os
import platform
import re
import subprocess
import sys
from pathlib import Path

from . import datasets, engine_bench, report, service_bench
from .validate import SCHEMA_VERSION, validate_manifest, validate_run

ROOT = Path(__file__).resolve().parents[2]
SUMMARIES = ROOT / "docs" / "benchmarks" / "results"
MARK = re.compile(r"(<!-- lab:begin (\S+) -->\n).*?(<!-- lab:end -->)", re.S)


def _out(*cmd):
    p = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT)
    return p.stdout.strip() if p.returncode == 0 else None


def environment():
    env = {
        "time_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "git_commit": _out("git", "rev-parse", "HEAD"),
        "git_dirty": bool(_out("git", "status", "--porcelain")),
        "host": {
            "platform": platform.platform(),
            "machine": platform.machine(),
            "python": platform.python_version(),
        },
        "load_average": _out("uptime"),
        "compiler": (_out("cc", "--version") or "").split("\n")[0],
    }
    if sys.platform == "darwin":
        env["host"].update(
            cpu=_out("sysctl", "-n", "machdep.cpu.brand_string"),
            ncpu=int(_out("sysctl", "-n", "hw.ncpu")),
            memory=int(_out("sysctl", "-n", "hw.memsize")),
        )
    else:
        cpu = re.search(r"model name\s*: (.*)", Path("/proc/cpuinfo").read_text())
        env["host"].update(cpu=cpu and cpu[1], ncpu=int(_out("nproc")))
    return env


def cmd_run(a):
    raw = Path(a.manifest).read_bytes()
    m = json.loads(os.path.expandvars(raw.decode()))
    errors = validate_manifest(m)
    if errors:
        sys.exit("\n".join(errors))
    if a.dry_run:
        runs = len(m["datasets"]) * len(m["systems"]) * m["repetitions"]
        print(f"{m['name']} ({m['level']}): {runs} runs; profile {m.get('profile')}")
        for d in m["datasets"]:
            print(f"  dataset {d}")
        for s in m["systems"]:
            print(f"  system {s}")
        return
    run_id = a.run_id or (
        f"{m['name']}-" + datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    )
    out = Path(a.out) / run_id
    out.mkdir(parents=True)  # an existing run ID is an error, never reused
    env = environment()
    if m["level"] == "L3":
        env.update(service_bench.environment(m))
    logf = open(out / "run.log", "w")

    def log(msg):
        print(msg, flush=True)
        print(msg, file=logf, flush=True)

    def load(spec):
        return datasets.load(
            spec["name"],
            spec["n"],
            m["config"]["tuning_queries"],
            m["config"]["queries"],
            seed=m["seed"],
        )

    bench = engine_bench if m["level"] == "L1" else service_bench
    results = bench.run(m, load, out, log)
    run = {
        "schema": SCHEMA_VERSION,
        "run_id": run_id,
        "level": m["level"],
        "manifest": m,
        "manifest_sha256": hashlib.sha256(raw).hexdigest(),
        "environment": env,
        "results": results,
    }
    (out / "results.json").write_text(json.dumps(run, indent=1, sort_keys=True) + "\n")
    errors = validate_run(run)
    if errors:
        sys.exit("INVALID RUN\n" + "\n".join(errors))
    write_report(run, out)
    log(f"wrote {out}")
    if any("failure" in r for r in results):
        sys.exit("some runs failed; see report.md")


def load_run(path):
    path = Path(path)
    run = json.loads((path / "results.json" if path.is_dir() else path).read_text())
    errors = validate_run(run)
    if errors:
        sys.exit(f"{path}: INVALID\n" + "\n".join(errors))
    return run


def write_report(run, out):
    (out / "report.md").write_text(f"# {run['run_id']}\n\n{report.tables(run)}")
    report.chart(run, out / "chart.svg")


def cmd_docs(a):
    """Regenerates (or with --check verifies) every marked section and chart."""
    stale = []

    def emit(path, text):
        if not path.exists() or path.read_text() != text:
            stale.append(str(path.relative_to(ROOT)))
            if not a.check:
                path.write_text(text)

    for summary in sorted(SUMMARIES.glob("*.json")):
        run = load_run(summary)
        if not a.check:
            report.chart(run, summary.with_suffix(".svg"))
        elif not summary.with_suffix(".svg").exists():
            stale.append(summary.with_suffix(".svg").name)
    for doc in [ROOT / "README.md", *sorted((ROOT / "docs" / "benchmarks").glob("*.md"))]:
        text = doc.read_text()
        emit(
            doc,
            MARK.sub(
                lambda x: x[1] + report.tables(load_run(SUMMARIES / f"{x[2]}.json")) + x[3], text
            ),
        )
    if a.check and stale:
        sys.exit("stale generated documentation: " + ", ".join(stale))
    print("up to date" if not stale else "updated " + ", ".join(stale))


def main():
    p = argparse.ArgumentParser(prog="aster_lab", description=__doc__)
    sub = p.add_subparsers(required=True)
    r = sub.add_parser("run")
    r.add_argument("manifest")
    r.add_argument("--out", default=str(ROOT / "bench-results"))
    r.add_argument("--run-id")
    r.add_argument("--dry-run", action="store_true")
    r.set_defaults(fn=cmd_run)
    v = sub.add_parser("validate")
    v.add_argument("path")
    v.set_defaults(fn=lambda a: print("valid", load_run(a.path)["run_id"]))
    t = sub.add_parser("report")
    t.add_argument("path")
    t.set_defaults(fn=lambda a: write_report(load_run(a.path), Path(a.path)))
    d = sub.add_parser("docs")
    d.add_argument("--check", action="store_true")
    d.set_defaults(fn=cmd_docs)
    a = p.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
