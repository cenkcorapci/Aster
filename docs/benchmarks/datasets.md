# Datasets

| Name | Vectors used | Dim | Metric | Source |
| --- | ---: | ---: | --- | --- |
| `sift` | first 100,000 of 1,000,000 | 128 | L2 | [ann-benchmarks](https://github.com/erikbern/ann-benchmarks) HDF5 |
| `glove` | first 100,000 of 1,183,514 | 100 | cosine | ann-benchmarks HDF5 |
| `fashion-mnist` | all 60,000 | 784 | L2 | ann-benchmarks HDF5 |
| `clustered-<dim>` | any | any | cosine | generated: 256 Gaussian clusters, unit length, seed 42 |

Downloads go to `~/.cache/aster-bench` (override with `ASTER_BENCH_CACHE`) and
must match the SHA-256 pinned in
[`datasets.py`](../../benchmarks/aster_lab/datasets.py). The files are not
redistributed here; check the original terms of SIFT, GloVe and Fashion-MNIST
before reusing them.

**Splits.** Base vectors come from the `train` split and queries from `test`, so
no query is its own answer. The first 500 queries are for tuning, the next 2,000
for reported numbers.

**Ground truth** is recomputed for the exact subset by brute force in blocked
NumPy, with the best candidates rescored in float64. Ties go to the lower id.
For cosine, vectors are normalized first and a zero vector scores 0. Tests check
it against a plain float64 scan and Faiss `IndexFlatL2`. Every result file
records checksums of the base vectors, queries and ground truth, and the
validator rejects a comparison whose members differ.

`clustered-768` stands in for text embeddings until a versioned embedding
dataset is added. It is easier than real embeddings: expect lower recall at the
same `ef` on real data. DBpedia and BGE corpora are pending.
