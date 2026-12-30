"""Deterministic Markdown and SVG from a results file."""

from collections import defaultdict

from .stats import (disk_bytes_per_vector, per_core, spread, vectors_per_gib)
from .validate import MIN_P99_SAMPLES


def fmt(v, digits=1):
    if v is None:
        return "–"
    if abs(v) >= 1000:
        return f"{v:,.0f}"
    return f"{v:.{digits}f}"


def rng(values, digits=1):
    s = spread(values)
    if s["runs"] == 1:
        return fmt(s["median"], digits)
    return f"{fmt(s['median'], digits)} ({fmt(s['min'], digits)}–{fmt(s['max'], digits)})"


def grouped(run):
    """{dataset: {system: [results in rep order]}}, in manifest order."""
    m, out = run["manifest"], {}
    for d in m["datasets"]:
        out[d["name"]] = {s["name"]: sorted(
            (r for r in run["results"]
             if r["dataset"]["name"] == d["name"] and r["system"] == s["name"]),
            key=lambda r: r["rep"]) for s in m["systems"]}
    return out


def load_name(load):
    if load["mode"] == "open":
        return f"open {load['rate']}/s"
    return f"closed c={load['concurrency']}"


def _dataset_title(results):
    d = next(iter(results.values()))[0]["dataset"]
    return f"{d['name']}, {d['n']:,} × {d['dim']}, {d['metric']}"


MISSED_TARGET = ("† Below the target. `ef` is chosen on tuning queries, and recall "
                 "is measured on others.")


def at_recall(points, target):
    """QPS of the first swept ef whose held-out recall reaches the target."""
    return next((p for p in sorted(points, key=lambda p: p["ef"])
                 if p["recall"] >= target), None)


def engine_tables(run):
    lines = []
    targets = run["manifest"]["config"]["recall_targets"]
    for systems in grouped(run).values():
        lines += [f"**{_dataset_title(systems)}**", "",
                  "| Engine | Build (s) | " + " | ".join(
                      f"QPS at recall ≥ {t:.2f} (ef)" for t in targets) + " |",
                  "| --- | ---: |" + " ---: |" * len(targets)]
        for name, reps in systems.items():
            ok = [r for r in reps if "failure" not in r]
            if not ok:
                lines.append(f"| {name} | failed: {reps[0]['failure'][:80]} |"
                             + " – |" * len(targets))
                continue
            cells = []
            for t in targets:
                hits = [at_recall(r["points"], t) for r in ok]
                if None in hits:
                    cells.append("not reached")
                else:
                    efs = sorted({h["ef"] for h in hits})
                    cells.append(f"{rng([h['qps'] for h in hits], 0)} "
                                 f"({'/'.join(map(str, efs))})")
            lines.append(f"| {name} | {rng([r['build_s'] for r in ok])} | "
                         + " | ".join(cells) + " |")
        lines.append("")
    return "\n".join(lines).rstrip() + "\n"


def service_tables(run):
    m, lines = run["manifest"], []
    cores = m["profile"]["cores"]
    for systems in grouped(run).values():
        title = _dataset_title(systems)
        missed = False
        lines += [f"**{title}: searches**", "",
                  "| Recall target | Load | System | ef | Recall@10 | QPS | p50 (ms) "
                  "| p95 (ms) | p99 (ms) | Server CPU ms/query | QPS/core | Errors |",
                  "| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
        for ti, target in enumerate(m["config"]["recall_targets"]):
            # Systems are compared at equal recall, so all have to reach it.
            if not all(r["targets"][ti]["attained"] for reps in systems.values()
                       for r in reps if "failure" not in r):
                continue
            for li, load in enumerate(m["config"]["loads"]):
                if load["mode"] != "closed":  # in the result file only
                    continue
                for name, reps in systems.items():
                    pts = [r["targets"][ti] for r in reps if "failure" not in r]
                    head = f"| {target:.2f} | {load_name(load)} | {name} |"
                    if not pts:
                        lines.append(f"{head} – | failed |" + " – |" * 7)
                        continue
                    ld = [p["loads"][li] for p in pts]
                    get = lambda k: [x[k] for x in ld]
                    # ef is chosen on other queries, so the target can be missed.
                    recalls = [p["recall"] for p in pts]
                    below = "†" if statistics.median(recalls) < target else ""
                    missed = missed or bool(below)
                    p99 = (rng(get("p99_ms"), 2)
                           if min(get("requests")) >= MIN_P99_SAMPLES else "n/a")
                    lines.append(
                        f"{head} {'/'.join(map(str, sorted({p['ef'] for p in pts})))} | "
                        f"{rng(recalls, 3)}{below} | {rng(get('qps'), 0)} | "
                        f"{rng(get('p50_ms'), 2)} | {rng(get('p95_ms'), 2)} | {p99} | "
                        f"{rng(get('server_cpu_ms_per_query'), 2)} | "
                        f"{rng([per_core(q, cores) for q in get('qps')], 0)} | "
                        f"{sum(get('errors'))} |")
        if missed:
            lines += ["", MISSED_TARGET]
        lines += ["", f"**{title}: load, memory and disk**", "",
                  "| System | Rows/request | Ingest (s) | Rows/s | Searchable (s) "
                  "| Settled (s) | CPU until settled (s) | Segments | cgroup memory (MiB) | of it anonymous "
                  "| Peak (MiB) | Vectors/GiB | Disk bytes/vector |",
                  "| --- |" + " ---: |" * 12]
        for name, reps in systems.items():
            ok = [r for r in reps if "failure" not in r]
            if not ok:
                lines.append(f"| {name} | failed: {reps[0]['failure'][:80]} |" + " – |" * 11)
                continue
            n = ok[0]["dataset"]["n"]
            cg = lambda k: [r["cgroup"][k] / 2**20 for r in ok]
            lines.append(
                f"| {name} | {ok[0]['ingest_batch']} | {rng([r['ingest_s'] for r in ok])} | "
                f"{rng([n / r['ingest_s'] for r in ok], 0)} | "
                f"{rng([r['searchable_s'] for r in ok])} | "
                f"{rng([r['settled_s'] for r in ok])} | "
                f"{rng([r['settled_cpu_s'] for r in ok])} | "
                f"{rng([r['segments'] for r in ok], 0)} | {rng(cg('memory_current'), 0)} | "
                f"{rng(cg('memory_anon'), 0)} | {rng(cg('memory_peak'), 0)} | "
                f"{rng([vectors_per_gib(n, r['cgroup']['memory_current']) for r in ok], 0)} | "
                f"{rng([disk_bytes_per_vector(r['disk_bytes'], n) for r in ok], 0)} |")
        lines.append("")
    fails = [r for r in run["results"] if "failure" in r]
    if fails:
        lines += ["**Failed runs**", ""] + [
            f"- {r['dataset']['name']} / {r['system']} / run {r['rep']}: "
            f"{r['failure'][:200]} ({r.get('container_state')})" for r in fails] + [""]
    return "\n".join(lines).rstrip() + "\n"


def tables(run):
    return engine_tables(run) if run["level"] == "L1" else service_tables(run)


# Validated categorical palette, fixed order; every series is also labelled.
COLORS = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100", "#4a3aa7"]
INK, MUTED, GRID = "#0b0b0b", "#52514e", "#e1e0d9"


def _figure(n, title):
    import matplotlib

    matplotlib.use("svg")
    import matplotlib.pyplot as plt

    plt.rcParams.update({"svg.hashsalt": "aster-lab", "font.size": 9,
                         "text.color": INK, "axes.labelcolor": MUTED,
                         "xtick.color": MUTED, "ytick.color": MUTED,
                         "axes.edgecolor": GRID, "axes.spines.top": False,
                         "axes.spines.right": False, "axes.grid": True,
                         "grid.color": GRID, "axes.axisbelow": True})
    fig, axes = plt.subplots(1, n, figsize=(4.6 * n, 3.7), squeeze=False)
    fig.suptitle(title, x=0.01, ha="left", fontsize=11)
    return fig, axes[0]


def _save(fig, path):
    # No creation date: the same results must give the same bytes.
    fig.savefig(path, format="svg", metadata={"Date": None}, facecolor="white")


CHART_MIN_RECALL = 0.98


def pareto_chart(run, path):
    data = grouped(run)
    fig, axes = _figure(len(data), "In-process search, one thread, "
                        f"recall@10 ≥ {CHART_MIN_RECALL}")
    for ax, systems in zip(axes, data.values()):
        for i, (name, reps) in enumerate(systems.items()):
            by_ef = defaultdict(list)
            for r in reps:
                for p in r.get("points", []):
                    by_ef[p["ef"]].append(p)
            if not by_ef:
                continue
            med = [(spread([p["recall"] for p in v])["median"],
                    spread([p["qps"] for p in v])["median"]) for _, v in sorted(by_ef.items())]
            med = [x for x in med if x[0] >= CHART_MIN_RECALL]
            if not med:
                continue
            ax.plot(*zip(*med), color=COLORS[i], lw=2, marker="osD^v"[i], ms=5, label=name)
        ax.set_yscale("log")
        ax.set_title(_dataset_title(systems), loc="left", fontsize=9)
        ax.set_xlabel("recall@10")
        ax.set_ylabel("queries/s (log scale)")
    axes[0].legend(frameon=False)
    fig.tight_layout()
    _save(fig, path)


def service_chart(run, path):
    """QPS bars at one recall target and the highest closed-loop concurrency."""
    data, cfg = grouped(run), run["manifest"]["config"]
    ti = cfg["recall_targets"].index(0.95)
    li = max((i for i, x in enumerate(cfg["loads"]) if x["mode"] == "closed"),
             key=lambda i: cfg["loads"][i]["concurrency"])
    p = run["manifest"]["profile"]
    fig, axes = _figure(len(data), "Service, recall@10 ≥ 0.95, "
                        f"{load_name(cfg['loads'][li])}, {p['cores']} cores, {p['memory']}")
    for ax, systems in zip(axes, data.values()):
        top = 0
        for i, (name, reps) in enumerate(systems.items()):
            pts = [r["targets"][ti] for r in reps if "failure" not in r]
            if not pts or not all(x["attained"] for x in pts):
                ax.text(i, 0, "failed" if not pts else "recall\nnot reached",
                        ha="center", va="bottom", color=MUTED)
                continue
            s = spread([x["loads"][li]["qps"] for x in pts])
            ax.bar(i, s["median"], width=0.55, color=COLORS[i])
            ax.errorbar(i, s["median"], yerr=[[s["median"] - s["min"]],
                        [s["max"] - s["median"]]], color=INK, lw=1, capsize=3)
            ax.annotate(fmt(s["median"], 0), (i, s["max"]), xytext=(0, 4),
                        textcoords="offset points", ha="center")
            top = max(top, s["max"])
        ax.set_xticks(range(len(systems)), list(systems))
        ax.set_ylim(0, top * 1.15 or 1)
        ax.grid(axis="x", visible=False)
        ax.set_title(_dataset_title(systems), loc="left", fontsize=9)
        ax.set_ylabel("queries/s, median and range")
    fig.tight_layout()
    _save(fig, path)


def chart(run, path):
    (pareto_chart if run["level"] == "L1" else service_chart)(run, path)
