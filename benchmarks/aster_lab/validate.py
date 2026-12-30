"""Rejects results that could not back a published claim."""

SCHEMA_VERSION = 1
REQUIRED = ("schema", "run_id", "level", "manifest", "manifest_sha256", "environment", "results")
PROVENANCE = (
    "source",
    "metric",
    "n",
    "dim",
    "base_sha256",
    "queries_sha256",
    "gt_sha256",
    "gt_method",
)
MIN_P99_SAMPLES = 10_000


def validate_manifest(m):
    errors = [
        f"manifest: missing {k}"
        for k in ("name", "schema", "level", "seed", "repetitions", "datasets", "systems", "config")
        if k not in m
    ]
    if errors:
        return errors
    if m["schema"] != SCHEMA_VERSION:
        errors.append(f"manifest: schema {m['schema']} unsupported")
    if m["level"] not in ("L1", "L3"):
        errors.append(f"manifest: level {m['level']} not implemented")
    if m.get("workload") not in (None, "collections", "sustained"):
        errors.append(f"manifest: unknown workload {m['workload']}")
    names = [s.get("name") for s in m["systems"]]
    if len(set(names)) != len(names):
        errors.append("manifest: duplicate system names")
    if m["repetitions"] < 1:
        errors.append("manifest: repetitions must be positive")
    if m["level"] == "L3":
        for k in ("server_cpuset", "client_cpuset", "cores", "memory"):
            if k not in m.get("profile", {}):
                errors.append(f"manifest: profile.{k} missing")
    return errors


def validate_run(run):
    errors = [f"missing {k}" for k in REQUIRED if k not in run]
    if errors:
        return errors
    errors += validate_manifest(run["manifest"])
    if errors:
        return errors  # what follows is read the way the manifest says
    env = run["environment"]
    for k in ("git_commit", "git_dirty", "host"):
        if k not in env:
            errors.append(f"environment.{k} missing")
    groups = {}
    for r in run["results"]:
        where = f"{r.get('dataset', {}).get('name')}/{r.get('system')}/{r.get('rep')}"
        ds = r.get("dataset", {})
        for k in PROVENANCE:
            if k not in ds:
                errors.append(f"{where}: dataset.{k} missing")
        # Everything compared on a dataset must share corpus and truth.
        ident = tuple(ds.get(k) for k in ("base_sha256", "queries_sha256", "gt_sha256"))
        if groups.setdefault(ds.get("name"), ident) != ident:
            errors.append(f"{where}: corpus differs within its comparison group")
        if "failure" in r:
            continue
        workload = run["manifest"].get("workload")
        if workload:
            found = (
                [r["recall_before"], r["recall_after"]]
                if workload == "sustained"
                else [r["after_restart"]["recall"]]
            )
            if not all(0 <= x <= 1 for x in found):
                errors.append(f"{where}: recall out of range")
            continue
        points = r["points"] if run["level"] == "L1" else [t for t in r["targets"] if t["attained"]]
        for p in points:
            if not 0 <= p["recall"] <= 1:
                errors.append(f"{where}: recall {p['recall']} out of range")
            for load in p.get("loads", []):
                if load["requests"] == 0:
                    errors.append(f"{where}: load point without successful requests")
    expected = {
        (d["name"], s["name"], i)
        for d in run["manifest"]["datasets"]
        for s in run["manifest"]["systems"]
        for i in range(run["manifest"]["repetitions"])
    }
    seen = {
        (r["dataset"]["name"], r["system"], r["rep"])
        for r in run["results"]
        if "name" in r.get("dataset", {})
    }
    for missing in sorted(expected - seen):
        errors.append(f"no result (not even a failure) for {missing}")
    return errors
