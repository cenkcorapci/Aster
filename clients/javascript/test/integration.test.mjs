// Against a running server: ASTER_URL=http://127.0.0.1:8080 npm test
// With ASTER_AUTH_URL and ASTER_AUTH_KEY also against one that needs a key.
import assert from "node:assert/strict";
import test from "node:test";
import { AsterError,
  connect,
  document,
  efSearch,
  encoding,
  fields,
  fusion,
  hnswEfConstruction,
  hnswM,
  index,
  ivfLists,
  ivfProbes,
  like,
  maxQps,
  maxVectors,
  memoryBudgetBytes,
  metadata,
  minScore,
  offset,
  probes,
  storageQuotaBytes,
  tagged,
  topK,
  weights,
  writtenAt, readConsistency, replicationFactor, writeConsistency } from "../dist/index.js";

const url = process.env.ASTER_URL;
const authUrl = process.env.ASTER_AUTH_URL;
const live = { skip: !url && "ASTER_URL not set" };
const ids = (hits) => hits.map((h) => h.id);

const withCollection = async (name, dimension, metric, use) => {
  const col = await connect(url).createCollection(name, dimension, metric);
  try {
    await use(col);
  } finally {
    await col.drop();
  }
};

test("round trip", live, () =>
  withCollection("js-round-trip", 2, "l2", async (col) => {
    await connect(`${url}/`).health();
    await col.upsert(document("a b", new Float32Array([1, 0]), tagged("x"), metadata('say "hi"\n😀')));
    await col.upsertAll([document("b", [0, 1]), document("c", [5, 5], tagged("x", "y"))]);

    const doc = await col.get("a b");
    assert.deepEqual([doc.vector, doc.tags, doc.metadata], [[1, 0], ["x"], 'say "hi"\n😀']);
    assert.deepEqual(ids(await col.search([0, 0.9], topK(2), efSearch(64))), ["b", "a b"]);
    assert.deepEqual(ids(await col.search([0, 1], tagged("x"))), ["a b", "c"]);
    assert.deepEqual(ids(await col.search([0, 1], tagged("x"), tagged("y"))), ["c"]);

    await col.flush();
    await col.remove("b");
    assert.equal(await col.get("b"), undefined);
  }));

test("the newest write wins", live, () =>
  withCollection("js-newest", 1, "l2", async (col) => {
    await col.upsert(document("a", [2], writtenAt(20)));
    await col.upsert(document("a", [1], writtenAt(10)));
    assert.deepEqual((await col.get("a")).vector, [2]);
  }));

test("ids are escaped", live, () =>
  withCollection("js-ids", 1, "l2", async (col) => {
    for (const id of ["pct%25", "ünï", "a+b", "x?y#z"]) {
      await col.upsert(document(id, [1]));
      assert.equal((await col.get(id)).id, id);
    }
  }));

test("errors", live, () =>
  withCollection("js-errors", 2, "cosine", async (col) => {
    const status = (s) => (e) => e instanceof AsterError && e.status === s;
    await assert.rejects(col.upsert(document("bad", [1])), status(400));
    // A batch is written as a whole or not at all.
    await assert.rejects(col.upsertAll([document("ok", [1, 0]), document("bad", [1])]), status(400));
    assert.equal(await col.get("ok"), undefined);
    await assert.rejects(connect(url).collection("js-none").search([1]), status(404));
    await assert.rejects(connect("http://127.0.0.1:1").health());
  }));

test("configuration and management", live, async () => {
  const aster = connect(url);
  const col = await aster.createCollection(
    "js-managed", 2, "l2", hnswM(8), hnswEfConstruction(50), maxVectors(1), storageQuotaBytes(1e6));
  try {
    const info = {
      name: "js-managed", dimension: 2, metric: "l2", index: "hnsw", encoding: "float32", hnswM: 8, hnswEfConstruction: 50, efSearch: 64,
      maxVectors: 1, memoryBudgetBytes: 0, maxQps: 0, storageQuotaBytes: 1e6,
    };
    assert.deepEqual(await col.info(), info);
    assert.equal((await col.configure(ivfProbes(9))).ivfProbes, 9);
    info.ivfProbes = 9;
    assert.deepEqual((await aster.listCollections()).find((c) => c.name === col.name), info);

    await col.upsert(document("a", [1, 0]));
    await assert.rejects(col.upsert(document("b", [0, 1])), (e) => e.status === 429);
    const changed = await col.configure(maxVectors(0), maxQps(1000), memoryBudgetBytes(1e8), efSearch(100));
    assert.deepEqual(changed, { ...info, maxVectors: 0, maxQps: 1000, memoryBudgetBytes: 1e8, efSearch: 100 });
    assert.deepEqual(await col.info(), changed);
    await col.upsert(document("b", [0, 1]));
    await assert.rejects(col.configure(hnswM(16)), (e) => e.status === 400);

    assert.ok((await aster.flushAll()) >= 1);
    assert.equal((await col.stats()).bufferedDocuments, 0);
    await col.remove("a");
    await col.flush();
    await col.compact();
    const { vectors, segments } = await col.stats();
    assert.deepEqual([vectors, segments], [1, 1]);
    const usage = await aster.usage();
    assert.ok(usage.collections >= 1 && usage.vectors >= 1 && usage.upserts >= 2);
  } finally {
    await col.drop();
  }
});

test("pages, minimum scores and stored documents", live, () =>
  withCollection("js-pages", 2, "l2", async (col) => {
    await col.upsertAll([0, 1, 2, 3].map((x) => document(`d${x}`, [x, 0], tagged(x % 2 ? "odd" : "even"))));
    assert.deepEqual(ids(await col.search([0, 0], topK(2), offset(1))), ["d1", "d2"]);
    assert.deepEqual(ids(await col.search([0, 0], minScore(-1))), ["d0", "d1"]);
    assert.deepEqual(ids(await col.search(like("d0"), topK(2))), ["d1", "d2"]);
    assert.deepEqual(ids(await col.search(like("d0"), tagged("even"))), ["d2"]);
    assert.deepEqual(await col.search([0, 0], topK(1)), [{ id: "d0", score: 0 }]);
    await assert.rejects(col.search(like("nobody")), (e) => e.status === 404);
  }));

test("named vectors", live, async () => {
  const aster = connect(url);
  const col = await aster.createCollection(
    "js-shop",
    {
      title: { dimension: 2 },
      image: { dimension: 3, metric: "l2", index: "ivf", encoding: "int8", ivfLists: 2 },
    },
    efSearch(90), hnswM(8), maxVectors(100));
  try {
    const info = await col.info();
    assert.deepEqual([info.dimension, info.metric, info.maxVectors], [5, undefined, 100]);
    assert.deepEqual(info.vectors, {
      title: {
        dimension: 2, metric: "cosine", index: "hnsw", encoding: "float32",
        hnswM: 8, hnswEfConstruction: 128, efSearch: 90,
      },
      image: { dimension: 3, metric: "l2", index: "ivf", encoding: "int8", ivfLists: 2 },
    });
    assert.deepEqual((await aster.listCollections()).find((c) => c.name === col.name), info);
    assert.equal((await col.configure(ivfProbes(5))).vectors.image.ivfProbes, 5);

    await col.upsertAll([
      document("both", { title: [1, 0.2], image: new Float32Array([1, 0, 0.2]) }, tagged("x")),
      document("title", { title: [1, 0] }, metadata("m")),
      document("image", { image: [1, 0, 0] }),
    ]);
    await col.upsert(document("far", { title: [-1, 0], image: [-1, 0, 0] }, tagged("x")));
    const { vector, vectors, metadata: text } = await col.get("title");
    assert.deepEqual([vector, vectors, text], [[], { title: [1, 0] }, "m"]);
    await col.upsert(await col.get("title")); // what was read can be written

    const near = { title: [1, 0], image: [1, 0, 0] };
    const weighted = (...options) => col.search(near, weights({ image: 3 }), fusion("score"), ...options);
    for (const flushed of [false, true]) {
      if (flushed) await col.flush();
      assert.deepEqual(ids(await col.search({ title: [1, 0] })), ["title", "both", "far"]);
      const hits = await col.search(near);
      assert.equal(hits[0].id, "both");
      assert.deepEqual(Object.keys(hits[0].scores).sort(), ["image", "title"]);
      assert.deepEqual(Object.keys(hits.find((h) => h.id === "title").scores), ["title"]);
      assert.deepEqual(ids(await weighted()), ["both", "image", "far", "title"]);
      assert.deepEqual(ids(await weighted(offset(1), topK(1))), ["image"]);
      assert.deepEqual(ids(await col.search(like("both"), fields("image"), probes(9))), ["image", "far"]);
      assert.deepEqual(ids(await col.search(like("both"), tagged("x"))), ["far"]);
      assert.deepEqual(ids(await col.search({ title: [1, 0] }, minScore(0.9))), ["title", "both"]);
    }
    await assert.rejects(col.search([1, 0]), (e) => e.status === 400);
  } finally {
    await col.drop();
  }
});

for (const [metric, settings, best] of [
  ["l1", [index("ivf"), encoding("float16"), ivfLists(2), ivfProbes(2)], 0],
  ["dot", [index("flat"), encoding("int8")], 5],
  ["cosine", [index("flat"), encoding("binary")], 0.67],
  ["hamming", [], 0],
  ["jaccard", [index("flat")], 1],
]) {
  test(`metric ${metric}`, live, async () => {
    const col = await connect(url).createCollection(`js-${metric}`, 4, metric, ...settings);
    try {
      const bits = metric === "hamming" || metric === "jaccard";
      const expected = settings.reduce((s, change) => change(s), { index: "hnsw", encoding: "bits" });
      const info = await col.info();
      assert.equal(info.metric, metric);
      for (const [key, value] of Object.entries(expected)) assert.equal(info[key], value);
      const a = bits ? [1, 1, 0, 0] : [1, 2, 0, 0];
      await col.upsertAll([document("a", a), document("b", bits ? [1, 1, 1, 0] : [-1, 2, 0, 0])]);
      await col.flush();
      const hits = await col.search(a);
      assert.deepEqual(ids(hits), ["a", "b"]);
      assert.ok(Math.abs(hits[0].score - best) < 0.1, `${hits[0].score}`);
    } finally {
      await col.drop();
    }
  });
}

test("many requests at once", live, () =>
  withCollection("js-concurrent", 2, "l2", async (col) => {
    const docs = Array.from({ length: 100 }, (_, i) => document(`d${i}`, [i, 0]));
    await Promise.all(docs.map(col.upsert));
    const found = await Promise.all(docs.map((d) => col.search(d.vector, topK(1))));
    assert.deepEqual(found.map(([h]) => h.id), docs.map((d) => d.id));
  }));

test("api key", { skip: !authUrl && "ASTER_AUTH_URL not set" }, async () => {
  const create = (config) => connect(authUrl, config).createCollection("js-auth", 1);
  await assert.rejects(create({}), (e) => e.status === 401);
  await (await create({ apiKey: process.env.ASTER_AUTH_KEY })).drop();
});

test("cluster", { skip: !process.env.ASTER_CLUSTER_URL && "ASTER_CLUSTER_URL not set" }, async () => {
  const cluster = connect(process.env.ASTER_CLUSTER_URL, { apiKey: process.env.ASTER_AUTH_KEY });
  const { enabled, nodeId, nodes } = await cluster.cluster();
  assert.deepEqual([enabled, nodeId, nodes.map((n) => n.id)], [true, "n1", ["n1", "n2", "n3"]]);
  const col = await cluster.createCollection(
    "js-cluster", 2, "l2", replicationFactor(2), writeConsistency("all"), readConsistency("one"));
  try {
    const { replicas, writeConsistency: write, readConsistency: read } = await col.info();
    assert.deepEqual([replicas.length, write, read], [2, "all", "one"]);
    const careful = col.withConsistency("all");
    await careful.upsert(document("a", [1, 0]));
    await careful.upsertAll([document("b", [0, 1])]);
    assert.equal((await careful.get("a")).id, "a");
    assert.deepEqual(ids(await careful.search([1, 0])), ["a", "b"]);
    await careful.remove("b");
    assert.equal(await careful.get("b"), undefined);
    const info = await col.configure(replicationFactor(3), readConsistency("quorum"));
    assert.deepEqual([info.replicationFactor, info.readConsistency], [3, "quorum"]);
    await assert.rejects(col.withConsistency("most").get("a"), (e) => e.status === 400);
  } finally {
    await col.drop();
  }
});

test("a single server is not a cluster", live, async () => {
  assert.deepEqual(await connect(url).cluster(), { enabled: false, nodes: [] });
});

test("options are pure", () => {
  const plain = document("a", [1]);
  const sale = tagged("sale")(plain);
  assert.deepEqual([plain.tags, sale.tags], [[], ["sale"]]);
});
