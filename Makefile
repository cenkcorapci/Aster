# Aster developer shortcuts.
#
# Bench (local kind + BusyBox nodes, mixed write/update/search):
#   make bench-local              # dims 256, 2048, 4096 (default matrix)
#   make bench-minio              # same + MinIO S3 simulation
#   make bench-clean              # delete kind cluster
#   make bench-test               # fast local dim smoke (bazel)
#
# Multi-tenant Catalog (mixed dims × row sizes):
#   make bench-multitenant-test   # gtest smoke
#   make bench-multitenant-smoke  # 3 tenants × 4 index sizes
#   make bench-multitenant        # 8 tenants × 9 sizes
#   make bench-multitenant-large  # 12 tenants × larger corpora
#
# Elastic scale (15↔50, RF=2, local + minio object stand-in):
#   make bench-scale-test         # ring rebalance unit tests
#   make bench-scale-smoke        # 3↔8 quick
#   make bench-scale              # 15↔50 local then minio backends
#
# Live simulation + Grafana (MinIO, scale, 50 indexes → 1B target):
#   make sim-grafana              # boot kind + Prometheus + Grafana
#   make sim-grafana-stop         # tear down
#
# Arduino / ESP32 firmware-in-emulator (PlatformIO + Espressif QEMU):
#   make sim-arduino              # build Tiny embedded firmware + QEMU ASTER_OK
#   make sim-arduino-native       # host smoke (no MCU)
#   make sim-arduino-clean
#
# Aster vs Milvus / Qdrant (Aster shards + competitor + MinIO, target 100M × 2048):
#   make bench-vs-milvus
#   make bench-vs-milvus-smoke
#   make bench-vs-milvus-clean
#   make bench-vs-qdrant
#   make bench-vs-qdrant-smoke
#   make bench-vs-qdrant-clean

# Performance lab (docs/benchmarks/): exact ground truth, equal limits.
#   make bench-smoke              # 5k vectors, Aster vs Qdrant, correctness only
#   make bench-engine             # in-process: Aster, hnswlib, Faiss, USearch
#   make bench-server             # HTTP services on 4 cores / 2 GiB
#   make bench-single-core        # HTTP services on 1 core / 1 GiB
#   make bench-lab-test           # offline harness tests
#   make bench-docs               # regenerate tables and charts from results
#   make bench-verify-docs        # fail if they are stale

.PHONY: bench-lab-venv bench-lab-test bench-smoke bench-engine bench-server \
	bench-single-core bench-million bench-small-memory \
	bench-collections bench-sustained bench-report bench-docs bench-verify-docs
.PHONY: format lint
.PHONY: help bench-local bench-minio bench-clean bench-test bench-vs-test install-test docker-image test \
	bench-vs-milvus bench-vs-milvus-smoke bench-vs-milvus-clean \
	bench-vs-qdrant bench-vs-qdrant-smoke bench-vs-qdrant-clean \
	bench-multitenant bench-multitenant-smoke bench-multitenant-large \
	bench-multitenant-test \
	bench-scale bench-scale-smoke bench-scale-test \
	sim-grafana sim-grafana-stop \
	sim-arduino sim-arduino-native sim-arduino-build sim-arduino-clean

ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
NODES ?= 50
TARGET_VECTORS ?= 100000000
DIMENSIONS ?= 256 2048 4096
DIMENSION ?=
DURATION ?= 180
IMAGE ?= aster:local
CLUSTER ?= aster-bench
TOP_K ?= 10
QUERIES ?= 50
MAX_NODES ?= 50
MIN_NODES ?= 15
START_NODES ?= 25
INDEXES ?= 50
TARGET_TOTAL_ROWS ?= 1000000000
SCALE_EVERY_SEC ?= 45
WORK_RPS ?= 20
export NODES TARGET_VECTORS DIMENSIONS DIMENSION DURATION IMAGE CLUSTER TOP_K QUERIES
export TENANTS CONCURRENT
export MAX_NODES MIN_NODES START_NODES INDEXES TARGET_TOTAL_ROWS SCALE_EVERY_SEC WORK_RPS
export FORCE_COLOR=1

help:
	@printf '%s\n' \
		'Aster Makefile' \
		'' \
		'  make bench-local               kind soak for dims $(DIMENSIONS)' \
		'  make bench-minio               kind soak + MinIO for dims $(DIMENSIONS)' \
		'  make bench-test                bazel micro-bench for 256/2048/4096' \
		'  make bench-clean               delete kind cluster $(CLUSTER)' \
		'  make bench-multitenant-test    multi-tenant Catalog gtest' \
		'  make bench-multitenant-smoke   3 tenants × mixed dim/rows' \
		'  make bench-multitenant         8 tenants × 9 dim/row indexes' \
		'  make bench-multitenant-large   12 tenants × larger corpora' \
		'  make bench-scale-test          rebalance / RF unit tests' \
		'  make bench-scale-smoke         elastic scale 3↔8' \
		'  make bench-scale               elastic scale 15↔50 (local+minio)' \
		'  make sim-grafana               live 50-node MinIO sim + Grafana' \
		'  make sim-grafana-stop          tear down aster-sim kind cluster' \
		'  make sim-arduino               ESP32 Tiny firmware + Espressif QEMU' \
		'  make sim-arduino-native        host smoke of Arduino harness' \
		'  make sim-arduino-clean         clean PlatformIO / flash cache' \
		'  make bench-vs-milvus           Aster vs Milvus (100M×2048 target)' \
		'  make bench-vs-milvus-smoke     tiny Aster vs Milvus smoke' \
		'  make bench-vs-milvus-clean     delete kind cluster aster-vs-milvus' \
		'  make bench-vs-qdrant           Aster vs Qdrant (100M×2048 target)' \
		'  make bench-vs-qdrant-smoke     tiny Aster vs Qdrant smoke' \
		'  make bench-vs-qdrant-clean     delete kind cluster aster-vs-qdrant' \
		'  make bench-vs-test             offline Milvus / Qdrant driver checks' \
		'  make bench-smoke               perf lab: quick Aster vs Qdrant check' \
		'  make bench-engine              perf lab: in-process ANN libraries' \
		'  make bench-server              perf lab: HTTP services, 4 cores' \
		'  make bench-single-core         perf lab: HTTP services, 1 core' \
		'  make bench-report RUN_ID=<id>  perf lab: rebuild one report' \
		'  make bench-docs                perf lab: regenerate docs from results' \
		'  make bench-verify-docs         perf lab: fail on stale docs' \
		'  make bench-lab-test            perf lab: offline harness tests' \
		'  make install-test              offline one-line installer check' \
		'  make docker-image              build BusyBox aster + aster-bench image' \
		'  make test                      bazel test //aster/...' \
		'  make format                    format C++ and Python' \
		'  make lint                      check formatting and Python' \
		'' \
		'Overrides: MAX_NODES MIN_NODES START_NODES INDEXES TARGET_TOTAL_ROWS' \
		'           SCALE_EVERY_SEC WORK_RPS DIMENSIONS TENANTS QUERIES'

docker-image:
	./scripts/docker-build.sh

format:
	./scripts/format.sh

lint:
	./scripts/lint.sh

test:
	bazel test //aster/...

bench-test:
	bazel test //aster/bench:bench_test --test_output=all

bench-multitenant-test:
	bazel test //aster/bench:multi_tenant_bench_test --test_output=all

bench-scale-test:
	bazel test //aster/distributed:distributed_test --test_output=all

bench-local: docker-image
	FORCE_COLOR=1 ./benchmarks/soak/run.sh local

bench-minio: docker-image
	FORCE_COLOR=1 ./benchmarks/soak/run.sh minio

bench-clean:
	-kind delete cluster --name "$(CLUSTER)"
	@echo "kind cluster $(CLUSTER) removed (if it existed)"

bench-multitenant-smoke:
	./benchmarks/multitenant/run.sh smoke

bench-multitenant:
	./benchmarks/multitenant/run.sh default

bench-multitenant-large:
	./benchmarks/multitenant/run.sh large

bench-scale-smoke:
	./benchmarks/scale/run.sh smoke both

bench-scale:
	./benchmarks/scale/run.sh full both

sim-grafana: docker-image
	SIM_CLUSTER=aster-sim FORCE_COLOR=1 ./simulations/grafana/run.sh start

sim-grafana-stop:
	SIM_CLUSTER=aster-sim ./simulations/grafana/run.sh stop

sim-arduino:
	FORCE_COLOR=1 ./simulations/arduino/run.sh all

sim-arduino-native:
	FORCE_COLOR=1 ./simulations/arduino/run.sh native

sim-arduino-build:
	FORCE_COLOR=1 ./simulations/arduino/run.sh build

sim-arduino-clean:
	./simulations/arduino/run.sh clean

bench-vs-milvus: docker-image
	# Unset NODES so the global NODES=50 export cannot inflate Aster shards.
	env -u NODES CLUSTER=aster-vs-milvus COMPARE_CLUSTER=aster-vs-milvus \
		FORCE_COLOR=1 ./benchmarks/compare-milvus/run.sh full

bench-vs-milvus-smoke: docker-image
	env -u NODES CLUSTER=aster-vs-milvus COMPARE_CLUSTER=aster-vs-milvus \
		FORCE_COLOR=1 ./benchmarks/compare-milvus/run.sh smoke

bench-vs-milvus-clean:
	-kind delete cluster --name aster-vs-milvus
	@echo "kind cluster aster-vs-milvus removed (if it existed)"

bench-vs-qdrant: docker-image
	env -u NODES CLUSTER=aster-vs-qdrant COMPARE_CLUSTER=aster-vs-qdrant \
		COMPARE_BACKEND=qdrant FORCE_COLOR=1 ./benchmarks/compare-milvus/run.sh full

bench-vs-qdrant-smoke: docker-image
	env -u NODES CLUSTER=aster-vs-qdrant COMPARE_CLUSTER=aster-vs-qdrant \
		COMPARE_BACKEND=qdrant FORCE_COLOR=1 ./benchmarks/compare-milvus/run.sh smoke

bench-vs-qdrant-clean:
	-kind delete cluster --name aster-vs-qdrant
	@echo "kind cluster aster-vs-qdrant removed (if it existed)"

bench-vs-test:
	cd benchmarks/compare-milvus/driver && ./run-tests.sh

install-test:
	./scripts/test-install.sh

LAB_VENV ?= $(ROOT)/.cache/aster-lab-venv
LAB := PYTHONPATH=$(ROOT)/benchmarks $(LAB_VENV)/bin/python -m aster_lab

$(LAB_VENV)/.ready: benchmarks/requirements.txt
	python3 -m venv $(LAB_VENV)
	$(LAB_VENV)/bin/pip install -q -r benchmarks/requirements.txt
	touch $@

bench-lab-venv: $(LAB_VENV)/.ready

bench-lab-test: bench-lab-venv
	$(LAB_VENV)/bin/python -m pytest -q benchmarks/tests

bench-smoke: bench-lab-venv docker-image
	$(LAB) run benchmarks/manifests/smoke.json

bench-engine: bench-lab-venv
	bazel build -c opt //aster/bench:ann_raw_bench
	$(LAB) run benchmarks/manifests/engine.json

bench-server: bench-lab-venv docker-image
	$(LAB) run benchmarks/manifests/service.json

bench-single-core: bench-lab-venv docker-image
	$(LAB) run benchmarks/manifests/single-core.json

# More rows, less memory, many collections, steady writes. Each takes up to an
# hour, so they are run one by one.
bench-million bench-small-memory bench-collections bench-sustained: \
		bench-%: bench-lab-venv
	$(LAB) run benchmarks/manifests/$*.json

bench-report: bench-lab-venv
	$(LAB) report bench-results/$(RUN_ID)

bench-docs: bench-lab-venv
	$(LAB) docs

bench-verify-docs: bench-lab-venv
	$(LAB) docs --check
