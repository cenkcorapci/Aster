# Aster and Apache Cassandra

Vector search in Aster 1.7.0 and in Apache Cassandra 5.0.9, with the same vectors, the same
resources and at equal recall. Measured 2026-12-29 on a rented server (AMD EPYC Milan, 8
dedicated virtual cores, 32 GB) that ran nothing else. Each cell is the median of three runs
with (min–max).

**They are different kinds of database.** Cassandra is a distributed database for many
servers that also has a vector index. Aster is a vector search engine for one server. This
compares vector search on one server and says nothing about what Cassandra is built for:
replication, scaling out and surviving the loss of machines.

## Findings

- **Searches:** Aster answers 9 to 11 times as many per second on GloVe, and 4 to 7 times as
  many on 768 dimensions.
- **Latency with 16 clients, GloVe at the 0.95 target:** half of the searches take up to 3.3 ms
  in Aster and 26 ms in Cassandra.
- **Memory:** Aster ends with 62 and 98 MiB, Cassandra with 2,168 and 2,287 MiB. Most of
  Cassandra's is the Java heap, which we set to 1.5 GiB and which it reserves at the start.
  Tuned for memory it would need less; how much less was not measured.
- **Loading 100,000 vectors:** 0.7 s against 47 s. Aster takes 256 rows per request, and
  Cassandra one, with 256 requests in flight.
- **Cassandra wins at recall 0.99 on GloVe:** Aster did not reach it within `ef` 512, the
  largest value tested. Cassandra did with a limit of 800, at 133 searches/s.

## Results

![Searches per second of Aster and Cassandra](results/cassandra.svg)

<!-- lab:begin cassandra -->
**glove, 100,000 × 100, cosine: searches**

| Recall target | Load | System | ef | Recall@10 | QPS | p50 (ms) | p95 (ms) | p99 (ms) | Server CPU ms/query | QPS/core | Errors |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.90 | closed c=1 | Aster 1.7.0 | 128 | 0.908 (0.908–0.908) | 2,848 (2,785–2,871) | 0.35 (0.35–0.36) | 0.41 (0.41–0.42) | 0.45 (0.45–0.46) | 0.32 (0.32–0.33) | 712 (696–718) | 0 |
| 0.90 | closed c=1 | Cassandra 5.0.9 | 120 | 0.916 (0.916–0.916) | 258 (256–259) | 3.82 (3.79–3.87) | 4.25 (4.24–4.33) | n/a | 3.90 (3.90–3.97) | 65 (64–65) | 0 |
| 0.90 | closed c=16 | Aster 1.7.0 | 128 | 0.908 (0.908–0.908) | 9,681 (9,176–9,925) | 1.61 (1.58–1.66) | 2.59 (2.46–3.05) | 3.72 (3.42–4.31) | 0.41 (0.40–0.43) | 2,420 (2,294–2,481) | 0 |
| 0.90 | closed c=16 | Cassandra 5.0.9 | 120 | 0.916 (0.916–0.916) | 861 (858–864) | 15.08 (14.80–15.15) | 42.82 (42.13–43.63) | n/a | 4.59 (4.58–4.62) | 215 (215–216) | 0 |
| 0.95 | closed c=1 | Aster 1.7.0 | 256 | 0.956 (0.956–0.956) | 1,512 (1,493–1,514) | 0.67 (0.66–0.67) | 0.81 (0.81–0.82) | 0.86 (0.86–0.87) | 0.63 (0.63–0.64) | 378 (373–379) | 0 |
| 0.95 | closed c=1 | Cassandra 5.0.9 | 200 | 0.948 (0.948–0.949) | 157 (156–159) | 6.34 (6.25–6.34) | 6.90 (6.78–6.97) | n/a | 6.51 (6.37–6.55) | 39 (39–40) | 0 |
| 0.95 | closed c=16 | Aster 1.7.0 | 256 | 0.956 (0.956–0.956) | 4,826 (4,804–4,842) | 3.30 (3.30–3.30) | 5.01 (4.91–5.25) | 6.39 (6.36–7.02) | 0.83 (0.83–0.83) | 1,206 (1,201–1,211) | 0 |
| 0.95 | closed c=16 | Cassandra 5.0.9 | 200 | 0.948 (0.948–0.949) | 522 (521–523) | 26.30 (26.05–26.52) | 64.71 (63.43–66.20) | n/a | 7.61 (7.57–7.61) | 131 (130–131) | 0 |
| 0.99 | closed c=1 | Aster 1.7.0 | – | not reached | – | – | – | – | – | – | – |
| 0.99 | closed c=1 | Cassandra 5.0.9 | 800 | 0.993 (0.993–0.994) | 46 (46–47) | 21.72 (21.43–21.91) | 23.44 (22.77–23.87) | n/a | 22.74 (22.33–22.89) | 11 (11–12) | 0 |
| 0.99 | closed c=16 | Aster 1.7.0 | – | not reached | – | – | – | – | – | – | – |
| 0.99 | closed c=16 | Cassandra 5.0.9 | 800 | 0.993 (0.993–0.994) | 133 (128–133) | 117.03 (116.94–121.62) | 187.36 (183.90–193.82) | n/a | 29.87 (29.79–31.03) | 33 (32–33) | 0 |

**glove, 100,000 × 100, cosine: load, memory and disk**

| System | Rows/request | Ingest (s) | Rows/s | Searchable (s) | Settled (s) | CPU until settled (s) | Segments | cgroup memory (MiB) | of it anonymous | Peak (MiB) | Vectors/GiB | Disk bytes/vector |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Aster 1.7.0 | 256 | 0.7 (0.6–0.7) | 147,712 (146,003–154,814) | 16.7 (16.6–17.1) | 16.8 (16.7–17.2) | 64.1 (63.6–65.4) | 1 (1–1) | 62 (62–62) | 4 (4–4) | 157 (156–157) | 1,660,295 (1,657,670–1,660,821) | 574 (574–574) |
| Cassandra 5.0.9 | 256 | 47.4 (47.4–47.7) | 2,109 (2,095–2,109) | 296.0 (286.3–299.9) | 296.0 (286.4–300.0) | 484.0 (471.5–488.6) | 1 (1–1) | 2,168 (2,167–2,169) | 2,008 (2,007–2,008) | 2,318 (2,312–2,319) | 47,227 (47,221–47,264) | 1,515 (1,515–1,515) |

**clustered-768, 30,000 × 768, cosine: searches**

| Recall target | Load | System | ef | Recall@10 | QPS | p50 (ms) | p95 (ms) | p99 (ms) | Server CPU ms/query | QPS/core | Errors |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.90 | closed c=1 | Aster 1.7.0 | 16 | 0.997 (0.997–0.997) | 4,029 (3,962–4,324) | 0.24 (0.23–0.25) | 0.29 (0.26–0.29) | 0.33 (0.30–0.33) | 0.22 (0.20–0.22) | 1,007 (990–1,081) | 0 |
| 0.90 | closed c=1 | Cassandra 5.0.9 | 10 | 0.971 (0.971–0.971) | 702 (696–764) | 1.39 (1.28–1.40) | 1.56 (1.45–1.59) | n/a | 1.38 (1.25–1.40) | 176 (174–191) | 0 |
| 0.90 | closed c=16 | Aster 1.7.0 | 16 | 0.997 (0.997–0.997) | 7,961 (7,536–8,497) | 1.76 (1.60–1.85) | 4.47 (4.36–4.71) | 5.84 (5.75–6.14) | 0.46 (0.43–0.48) | 1,990 (1,884–2,124) | 0 |
| 0.90 | closed c=16 | Cassandra 5.0.9 | 10 | 0.971 (0.971–0.971) | 2,022 (2,011–2,199) | 6.43 (5.98–6.56) | 17.73 (16.12–17.94) | 28.01 (26.02–29.08) | 1.95 (1.79–1.96) | 506 (503–550) | 0 |
| 0.95 | closed c=1 | Aster 1.7.0 | 16 | 0.997 (0.997–0.997) | 4,014 (3,956–4,295) | 0.24 (0.23–0.25) | 0.29 (0.26–0.30) | 0.32 (0.30–0.35) | 0.22 (0.21–0.22) | 1,004 (989–1,074) | 0 |
| 0.95 | closed c=1 | Cassandra 5.0.9 | 10 | 0.971 (0.971–0.971) | 706 (678–759) | 1.38 (1.29–1.43) | 1.56 (1.49–1.62) | n/a | 1.34 (1.26–1.41) | 176 (169–190) | 0 |
| 0.95 | closed c=16 | Aster 1.7.0 | 16 | 0.997 (0.997–0.997) | 7,954 (7,552–8,488) | 1.75 (1.61–1.86) | 4.49 (4.37–4.68) | 5.92 (5.75–6.13) | 0.46 (0.43–0.48) | 1,988 (1,888–2,122) | 0 |
| 0.95 | closed c=16 | Cassandra 5.0.9 | 10 | 0.971 (0.971–0.971) | 2,064 (1,953–2,211) | 6.27 (5.85–6.81) | 17.50 (16.61–18.00) | 28.79 (26.82–29.12) | 1.91 (1.78–2.01) | 516 (488–553) | 0 |
| 0.99 | closed c=1 | Aster 1.7.0 | 16 | 0.997 (0.997–0.997) | 4,069 (3,954–4,329) | 0.24 (0.22–0.25) | 0.28 (0.26–0.29) | 0.33 (0.30–0.33) | 0.22 (0.20–0.22) | 1,017 (988–1,082) | 0 |
| 0.99 | closed c=1 | Cassandra 5.0.9 | 15 | 0.994 (0.994–0.994) | 623 (606–683) | 1.57 (1.43–1.61) | 1.78 (1.62–1.80) | n/a | 1.55 (1.43–1.60) | 156 (152–171) | 0 |
| 0.99 | closed c=16 | Aster 1.7.0 | 16 | 0.997 (0.997–0.997) | 8,284 (7,882–8,957) | 1.65 (1.49–1.75) | 4.40 (4.22–4.57) | 5.84 (5.65–6.07) | 0.45 (0.42–0.47) | 2,071 (1,970–2,239) | 0 |
| 0.99 | closed c=16 | Cassandra 5.0.9 | 15 | 0.994 (0.994–0.994) | 1,761 (1,749–1,903) | 7.37 (6.83–7.68) | 19.96 (19.26–20.72) | 31.43 (31.30–34.35) | 2.24 (2.07–2.25) | 440 (437–476) | 0 |

**clustered-768, 30,000 × 768, cosine: load, memory and disk**

| System | Rows/request | Ingest (s) | Rows/s | Searchable (s) | Settled (s) | CPU until settled (s) | Segments | cgroup memory (MiB) | of it anonymous | Peak (MiB) | Vectors/GiB | Disk bytes/vector |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Aster 1.7.0 | 256 | 1.3 (1.2–1.4) | 22,699 (21,391–24,674) | 7.9 (7.3–8.2) | 14.2 (14.0–14.5) | 39.7 (36.9–40.7) | 1 (1–1) | 98 (98–99) | 2 (2–2) | 248 (238–248) | 311,952 (311,841–312,126) | 3,231 (3,231–3,231) |
| Cassandra 5.0.9 | 256 | 52.8 (49.0–52.8) | 569 (568–613) | 360.1 (358.6–368.1) | 360.2 (358.7–368.2) | 608.6 (593.4–616.5) | 1 (1–1) | 2,287 (2,282–2,307) | 2,018 (2,014–2,039) | 2,537 (2,515–2,563) | 13,433 (13,314–13,460) | 8,817 (8,817–8,817) |
<!-- lab:end -->

## How to read the numbers

- **Recall is chosen on other queries than it is measured on.** That is how Cassandra ends at
  0.948 for the target 0.95 on GloVe.
- **On 768 dimensions Aster's recall is higher than needed**, 0.997 at the smallest `ef`
  tested, so its speed at the lower targets is understated. These vectors are synthetic and
  easy to search.
- **The `ef` column means something else for Cassandra.** It has no setting for search effort
  in CQL. The usual way to find better matches is to ask for more rows, so the column is the
  `LIMIT`, and the first 10 rows count.
- **"Searchable" is after `nodetool flush` and `nodetool compact` for Cassandra**, so that
  both search one merged index. Its rows can be found as soon as they are written, as in
  Aster. They were flushed and indexed after about 65 s on GloVe and 89 s on 768
  dimensions; the rest is the merge into one table.

## Setup

| | Aster | Cassandra |
| --- | --- | --- |
| Version | 1.7.0, image built from commit `3e6993a` | 5.0.9, official tarball, Java 17 (Temurin 17.0.21.1) |
| Configuration | Defaults | `cassandra_latest.yaml`, heap 1.5 GiB |
| Index | HNSW, `m` 16, `ef_construction` 200 | SAI vector index, 16 connections, beam width 200 |
| Protocol | JSON over HTTP | CQL binary protocol, prepared statements |
| Written to disk | Every few milliseconds | Commit log every 10 s |

- Both servers got 4 virtual cores and 3 GiB, and the client the other 4. Four virtual cores
  are two physical ones here.
- Every measurement follows 15 seconds of warm-up at full load, so that Java has compiled the
  code.
- One client program drives both. For Cassandra it has a small CQL implementation, which is
  part of the [benchmark lab](../../benchmarks/aster_lab/loadgen.py).
- The rest is as in the [methodology](methodology.md).

## Limits

- Cassandra's vector library can use SIMD instructions through a Java interface that needs
  Java 20 or newer, and Cassandra 5.0 supports 11 and 17. It ran without them. A later
  Cassandra on a newer Java can be much faster.
- One server and one copy of the data. No filters, no writes during searches, no restarts.
- At most 100,000 vectors, so all data fits in memory.
- We make Aster and are no Cassandra experts. If a setting treats it unfairly, please open an
  issue.

## Reproduce

Unpack the [Cassandra 5.0.9 tarball](https://archive.apache.org/dist/cassandra/5.0.9/) to
`cassandra/` and a Java 17 runtime for Linux (glibc) to `jre/` in one directory. A run takes
about an hour on 8 cores.

```bash
make docker-image bench-lab-venv      # aster:local, from tag v1.7.0
cd benchmarks
CASSANDRA_HOME_DIR=/path/to/that/directory \
  ../.cache/aster-lab-venv/bin/python -m aster_lab run manifests/cassandra.json
```

The [raw results](results/cassandra.json) include the configuration and the checksums of the
data.
