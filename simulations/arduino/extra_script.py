"""Compile Aster Tiny sources from the monorepo into this PlatformIO firmware."""

from pathlib import Path

Import("env")  # noqa: F821 — provided by PlatformIO

ROOT = Path(env["PROJECT_DIR"]).resolve().parents[1]
BUILD = Path(env.subst("$BUILD_DIR")) / "aster_tiny"
BUILD.mkdir(parents=True, exist_ok=True)

# What //aster/embedded links. A missing file shows as an undefined symbol.
ASTER_SOURCES = [
    "aster/columns/column.cc",
    "aster/columns/column_store.cc",
    "aster/columns/postings.cc",
    "aster/columns/text_analyzer.cc",
    "aster/core/hash.cc",
    "aster/embedded/db.cc",
    "aster/index/exact_index.cc",
    "aster/index/row_table.cc",
    "aster/index/tags.cc",
    "aster/platform/memory_storage.cc",
    "aster/query/topk.cc",
    "aster/storage/memtable.cc",
    "aster/storage/segment.cc",
    "aster/storage/segment_merge.cc",
    "aster/vector/code_kernels.cc",
    "aster/vector/distance.cc",
    "aster/vector/packed_scorer.cc",
    "aster/vector/vector_encoding.cc",
]

objs = []
for rel in ASTER_SOURCES:
    src = ROOT / rel
    if not src.is_file():
        raise SystemExit(f"sim-arduino: missing Aster source: {src}")
    target = BUILD / (rel.replace("/", "_") + ".o")
    objs.append(env.Object(target=str(target), source=str(src)))

# Link the compiled Aster objects into the firmware.
env.Append(LIBS=objs)
