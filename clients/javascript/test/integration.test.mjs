// Against a running server: ASTER_URL=http://127.0.0.1:8080 npm test
// With ASTER_AUTH_URL and ASTER_AUTH_KEY also against one that needs a key.
import assert from "node:assert/strict";
import test from "node:test";
import {
  AsterError,
  aggregate,
  candidates,
  columns,
  connect,
  datacenters,
  document,
  efSearch,
  fastTags,
  encoding,
  fields,
  fusion,
  groupBy,
  hnswEfConstruction,
  hnswM,
  index,
  ivfLists,
  ivfProbes,
  like,
  match,
  maxQps,
  maxVectors,
  memoryBudgetBytes,
  metadata,
  minScore,
  offset,
  probes,
  readConsistency,
  replicationFactor,
  select,
  sort,
  sparse,
  storageQuotaBytes,
  tagged,
  topK,
  ttlSeconds,
  values,
  virtualNodes,
  weight,
  weights,
  where,
  writeConsistency,
  writtenAt,
} from "../dist/index.js";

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
    assert.deepEqual(ids(await col.search([0, 1], tagged("x"), tagged("y"), fastTags())), ["c"]);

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
      ttlSeconds: 0, virtualNodes: 1,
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
  ["l2", [encoding("int10")], 0],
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

test("columns", live, async () => {
  const col = await connect(url).createCollection(
    "js-columns", 2, "l2",
    columns({
      title: { type: "string", search: true, stemmer: "english", stopwords: ["_english_", "foo"], foldAccents: false, maxLength: 30 },
      price: "float", stock: "int", debt: "bignumber", brand: { type: "string", search: false },
      notes: "text", extra: "json", terms: "sparse",
    }));
  try {
    const info = await col.info();
    assert.deepEqual(info.columns.price, { type: "float" });
    assert.deepEqual(info.columns.title, {
      type: "string", search: true, tokenizer: "word", stemmer: "english", stopwords: ["_english_", "foo"],
      lowercase: true, foldAccents: false, turkish: false, minLength: 1, maxLength: 30, k1: 1.2, b: 0.75,
    });
    // What was read can be used again.
    const copy = await connect(url).createCollection("js-columns-copy", 2, "l2", columns(info.columns));
    assert.deepEqual((await copy.info()).columns, info.columns);
    await copy.drop();

    const a = {
      title: "The desk lamps", price: 9.5, stock: 2n ** 53n + 1n, brand: "acme", notes: 'say "hi"\\ \n😀 n1: 2',
      extra: { k: [1, null, true, 1.5], "n5 \"": -(2n ** 70n), s: "n5", empty: {} },
      terms: { indices: [3, 7], values: [0.5, 1.5] },
    };
    await col.upsert(document(
      "a", [1, 0], values({ ...a, debt: "0.10", terms: sparse({ 7: 1.5, 3: 0.5 }) }), metadata('n"1"')));
    await col.upsertAll([
      document("b", [2, 0], values({ title: "Lamp" }), values({ price: 20, brand: "acme", stock: undefined })),
      document("c", [3, 0], values({ title: "chair", brand: "other", price: 15 })),
      document("d", [4, 0], values({ terms: sparse(new Uint32Array([3]), [2]) })),
    ]);

    const near = (...options) => col.search([1, 0], ...options);
    for (const flushed of [false, true]) {
      if (flushed) await col.flush();
      const doc = await col.get("a");
      assert.deepEqual(doc.columns, { ...a, debt: "0.1" });
      assert.deepEqual([doc.vector, doc.metadata], [[1, 0], 'n"1"']);
      await col.upsert(doc); // what was read can be written
      assert.deepEqual((await col.get("a")).columns, doc.columns);

      assert.deepEqual(ids(await col.search(match("title", "the lamp"))), ["b", "a"]);
      assert.deepEqual(ids(await col.search(match("title", "desk lamp", { all: true }), topK(5))), ["a"]);
      assert.deepEqual(ids(await col.search(match("terms", sparse({ 3: 1 })))), ["d", "a"]);
      const both = await near(match("title", "chair", { weight: 3 }), weight(0.5));
      assert.equal(both[0].id, "c");
      assert.deepEqual(Object.keys(both[0].scores).sort(), ["title", "vector"]);
      assert.equal((await near(match("title", "chair"), match("terms", sparse({ 3: 1 })), fusion("score"))).length, 4);
      assert.deepEqual(ids(await col.search(like("b"), match("title", "chair", { weight: 9 }))).slice(0, 1), ["c"]);

      for (const [conditions, expected] of [
        [[{ price: { lt: 16 } }], ["a", "c"]],
        [[{ price: { gt: 9.5, lte: 20 }, brand: "acme" }], ["b"]],
        [[{ brand: ["other"], price: 15 }], ["c"]],
        [[{ brand: "other" }, { brand: null }], ["c", "d"]],
        [[{ brand: { notIn: ["other"] } }], ["a", "b"]],
        [[{ brand: { in: ["other"] } }], ["c"]],
        [[{ brand: { ne: null } }], ["a", "b", "c"]],
        [[{ title: { contains: "amp" } }], ["a", "b"]],
        [[{ title: { prefix: "Lamp" } }], ["b"]],
        [[{ stock: 2n ** 53n + 1n }], ["a"]],
        [[{ stock: { eq: 2n ** 53n } }], []],
        [[{ stock: ["9007199254740993"] }], ["a"]],
        [[{ debt: "0.1" }], ["a"]],
        [[{ notes: a.notes }], ["a"]],
      ]) {
        assert.deepEqual(ids(await near(where(...conditions))), expected, String(Object.keys(conditions[0])));
      }
      assert.deepEqual(ids(await near(sort("-price"))), ["b", "c", "a", "d"]);
      assert.deepEqual(ids(await near(sort("brand", "-price"))), ["b", "a", "c", "d"]);
      assert.deepEqual(ids(await near(candidates(2), sort("-price"))), ["b", "a"]);

      const some = await near(topK(2), select("stock", "terms"));
      assert.deepEqual(some.map((h) => h.columns), [{ stock: a.stock, terms: a.terms }, {}]);
      assert.deepEqual(some.groups, []);
      assert.deepEqual((await near(topK(1), select("*")))[0].columns, { ...a, debt: "0.1" });

      const hits = await near(
        groupBy("brand"),
        aggregate({ n: "count", cheapest: { min: "price" }, titles: { count: "title" }, stock: { max: "stock" }, debt: { sum: "debt" } }));
      assert.deepEqual(ids(hits), ["a", "c", "d"]);
      assert.deepEqual(hits.groups.map((g) => [g.value, ids(g.hits), g.count]), [
        ["acme", ["a"], 2], ["other", ["c"], 1], [null, ["d"], 1]]);
      assert.deepEqual(hits.groups[0].aggregates, { n: 2, cheapest: 9.5, titles: 2, stock: a.stock, debt: "0.1" });
      assert.deepEqual((await near(groupBy("brand", 2), topK(1))).groups.map((g) => ids(g.hits)), [["a", "b"]]);
      assert.deepEqual((await near(groupBy("stock"))).groups[0].value, a.stock);
      const [all] = (await near(where({ price: { lt: 0 } }), aggregate({ n: "count" }))).groups;
      assert.deepEqual(all, { value: null, hits: [], count: 0, aggregates: { n: 0 } });
    }

    for (const option of [where({ nope: 1 }), where(), where({}), sort(), select("nope"), match("price", "x")]) {
      await assert.rejects(near(option), (e) => e.status === 400);
    }
    await assert.rejects(near(where({ price: 5, brand: undefined })), TypeError);
    await assert.rejects(near(where({ price: { lt: undefined } })), TypeError);
    await assert.rejects(near(where({ price: NaN })), RangeError);
    await assert.rejects(col.upsert(document("x", [1, 0], values({ price: NaN }))), RangeError);
    await assert.rejects(col.upsert(document("x", [1, 0], values({ nope: 1 }))), (e) => e.status === 400);
  } finally {
    await col.drop();
  }
});

test("numbers keep their digits", live, async () => {
  const col = await connect(url).createCollection(
    "js-digits", 1, "dot", columns({ i: "int", f: "float", n: "bignumber", j: "json" }));
  try {
    const long = 123456789012345678901234567890n;
    for (const [written, read = written] of [
      [{ i: 2n ** 63n - 1n }],
      [{ i: -(2n ** 63n) }],
      [{ i: Number.MAX_SAFE_INTEGER }],
      [{ i: 5n }, { i: 5 }],
      [{ i: "9007199254740993" }, { i: 2n ** 53n + 1n }],
      [{ n: long }, { n: String(long) }],
      [{ n: "12345678901234567890.05" }],
      [{ f: 0.1234567890123456 }],
      [{ f: 1e300 }],
      [{ j: { text: `n${long} "${long}"`, [`n${long}`]: [long, -1.5e-7, 0.12345678901234568], t: "\\" } }],
      [{ j: long }],
      [{ j: `${long}` }],
      [{ j: null }, {}],
    ]) {
      await col.upsert(document("a", [1], values(written)));
      assert.deepEqual((await col.get("a")).columns, read);
      assert.deepEqual((await col.search([1], select("*")))[0].columns, read);
    }
    // Long strings full of escapes, beside a bigint.
    const text = '\\"x\n'.repeat(1e6);
    await col.upsert(document("a", [1], values({ i: 2n ** 60n, j: '\\"x\\'.repeat(5000) }), metadata(text)));
    const read = await col.get("a");
    assert.ok(read.metadata === text && read.columns.j === '\\"x\\'.repeat(5000));
    assert.equal(read.columns.i, 2n ** 60n);
    // Large numbers of a vector and scores are still numbers.
    const large = 2 ** 55;
    await col.upsert(document("a", [large], values({ i: 2n ** 60n })));
    const { vector: [stored] } = await col.get("a");
    assert.equal(Math.fround(stored), large); // it comes with the digits of a float32
    assert.equal(typeof (await col.search([large]))[0].score, "number");
    await assert.rejects(col.upsert(document("a", [1], values({ i: 2n ** 63n }))), (e) => e.status === 400);
    const cycle = {};
    cycle.cycle = cycle;
    await assert.rejects(col.upsert({ ...document("a", [1]), timestamp: cycle }), TypeError);
  } finally {
    await col.drop();
  }
});

test("columns without vectors", live, async () => {
  const col = await connect(url).createCollection(
    "js-texts", columns({ body: { type: "text", search: true, tokenizer: "prefix" } }), maxVectors(10));
  try {
    const info = await col.info();
    assert.deepEqual([info.dimension, info.metric, info.maxVectors], [0, undefined, 10]);
    await col.upsert(document("1", values({ body: "hello wörld" })));
    await col.upsertAll([document("2", values({ body: "worlds" }), tagged("t")), document("3")]);
    assert.deepEqual(ids(await col.search(match("body", "World"))).sort(), ["1", "2"]);
    assert.deepEqual(ids(await col.search(match("body", "wor"), tagged("t"))), ["2"]);
    const doc = await col.get("1");
    assert.deepEqual([doc.vector, doc.columns], [[], { body: "hello wörld" }]);
    await col.upsert(doc);
    assert.deepEqual((await col.get("3")).columns, {});
    await assert.rejects(col.search([1]), (e) => e.status === 400);
  } finally {
    await col.drop();
  }
});

test("columns beside named vectors", live, async () => {
  const col = await connect(url).createCollection(
    "js-both", { image: { dimension: 1, metric: "l2" } }, columns({ title: { type: "string", search: true } }));
  try {
    await col.upsertAll([
      document("a", { image: [1] }, values({ title: "lamp" })),
      document("b", { image: [2] }, values({ title: "chair" })),
    ]);
    const hits = await col.search({ image: [1] }, match("title", "lamp"), weights({ image: 2 }));
    assert.equal(hits[0].id, "a");
    assert.deepEqual(Object.keys(hits[0].scores).sort(), ["image", "title"]);
  } finally {
    await col.drop();
  }
});

test("time to live", live, async () => {
  const col = await connect(url).createCollection("js-ttl", 1, "l2", ttlSeconds(3599.5));
  try {
    assert.equal((await col.info()).ttlSeconds, 3600);
    await col.upsertAll([document("hour", [1]), document("short", [1], ttlSeconds(0.2))]);
    await col.upsert(document("stays", [1], ttlSeconds(0)));
    assert.equal((await col.get("stays")).expiresAt, undefined);
    const { expiresAt, timestamp } = await col.get("hour");
    assert.ok(Math.abs((expiresAt - timestamp) / 1e6 - 3600) <= 1);
    for (const wrong of [-0.5, NaN, Infinity]) {
      await assert.rejects(col.upsert(document("x", [1], ttlSeconds(wrong))), RangeError);
    }
    assert.equal((await col.configure(ttlSeconds(0))).ttlSeconds, 0);
    await new Promise((resolve) => setTimeout(resolve, 1200));
    assert.equal(await col.get("short"), undefined);
    assert.deepEqual(ids(await col.search([1])).sort(), ["hour", "stays"]);
  } finally {
    await col.drop();
  }
});

test("running searches can be seen and stopped", live, async () => {
  const name = "js tests ü&";
  const aster = connect(url, { name });
  assert.deepEqual(await aster.queries(name), []);
  assert.equal(await aster.stopQueries(name), 0);
  await assert.rejects(aster.stopQuery("nothing/?"), (e) => e.status === 404);
  await assert.rejects(aster.stopQueries(""), (e) => e.status === 400);

  const col = await aster.createCollection("js-slow", columns({ body: { type: "text", search: true } }));
  try {
    // Slow, as nothing of it is in a segment.
    const body = values({ body: "one two three four five six seven" });
    await col.upsertAll(Array.from({ length: 10_000 }, (_, i) => document(`${i}`, body)));
    const stopped = { one: 0, all: 0 };
    let seen;
    let done = false;
    const search = async () => {
      while (!done) {
        await col.search(match("body", "one two three"), topK(1000)).catch((e) => assert.equal(e.status, 499));
      }
    };
    const searches = Promise.all([search(), search(), search()]);
    const end = Date.now() + 20_000;
    while (!(seen && stopped.one && stopped.all) && Date.now() < end) {
      const [query] = await aster.queries(name);
      if (query) {
        seen = query;
        await aster.stopQuery(query.id).then(() => stopped.one++, (e) => assert.equal(e.status, 404));
      }
      stopped.all += await aster.stopQueries(name);
    }
    done = true;
    await searches;
    assert.ok(stopped.one && stopped.all, JSON.stringify(stopped));
    const { id, runningMs, ...rest } = seen;
    assert.deepEqual(rest, { client: name, collection: "js-slow", operation: "search" });
    assert.deepEqual([typeof id, typeof runningMs], ["string", "number"]);
    assert.deepEqual(await connect(url).queries("somebody else"), []);
  } finally {
    await col.drop();
  }
});

test("api key", { skip: !authUrl && "ASTER_AUTH_URL not set" }, async () => {
  const create = (config) => connect(authUrl, config).createCollection("js-auth", 1);
  await assert.rejects(create({}), (e) => e.status === 401);
  await (await create({ apiKey: process.env.ASTER_AUTH_KEY })).drop();
});

test("cluster", { skip: !process.env.ASTER_CLUSTER_URL && "ASTER_CLUSTER_URL not set" }, async () => {
  const cluster = connect(process.env.ASTER_CLUSTER_URL, { apiKey: process.env.ASTER_AUTH_KEY });
  const { enabled, nodeId, nodes, settled } = await cluster.cluster();
  assert.deepEqual([enabled, nodeId, nodes.map((n) => n.id)], [true, "n1", ["n1", "n2", "n3"]]);
  assert.deepEqual(nodes.map((n) => n.datacenter), ["west", "west", "east"]);
  assert.equal(nodes[2].rack, "rack3");
  assert.equal(settled, true);
  await assert.rejects(cluster.removeNode("missing", true), (e) => e.status === 404);
  const copies = { west: 1, east: 1 };
  const col = await cluster.createCollection(
    "js-cluster", 2, "l2", datacenters(copies), writeConsistency("each_quorum"), readConsistency("local_quorum"));
  try {
    const { replicas, writeConsistency: write, readConsistency: read, datacenters: policy } = await col.info();
    assert.deepEqual([replicas.length, write, read, policy], [2, "each_quorum", "local_quorum", copies]);
    const careful = col.withConsistency("each_quorum");
    await careful.upsert(document("a", [1, 0]));
    await careful.upsertAll([document("b", [0, 1])]);
    assert.equal((await careful.get("a")).id, "a");
    assert.deepEqual(ids(await careful.search([1, 0])), ["a", "b"]);
    await careful.remove("b");
    assert.equal(await careful.get("b"), undefined);
    const changed = await col.configure(readConsistency("local_one"), writeConsistency("quorum"));
    assert.deepEqual([changed.readConsistency, changed.writeConsistency], ["local_one", "quorum"]);
    const split = await cluster.createCollection("js-parts", 2, "cosine", virtualNodes(8));
    try {
      assert.equal((await split.info()).virtualNodes, 8);
      await split.upsertAll(Array.from({ length: 50 }, (_, i) => document(`${i}`, [1, i])));
      assert.deepEqual(ids(await split.search([1, 0], topK(3))), ["0", "1", "2"]);
    } finally {
      await split.drop();
    }
    await assert.rejects(col.withConsistency("most").get("a"), (e) => e.status === 400);
    const resized = await col.configure(virtualNodes(2));
    assert.equal(resized.resizingTo ?? resized.virtualNodes, 2);
  } finally {
    await col.drop();
  }
});

test("metrics and failover", live, async () => {
  const text = await connect(url).metrics();
  assert.match(text, /aster_build_info/);
  await connect(["http://127.0.0.1:1", url], { timeoutMs: 1000 }).health();
  if (authUrl) {
    await assert.rejects(connect([authUrl, url]).usage(), (e) => e instanceof AsterError && e.status === 401);
  }
});

test("a single server is not a cluster", live, async () => {
  assert.deepEqual(await connect(url).cluster(), { enabled: false, nodes: [] });
  await withCollection("standalone-consistency", 2, "l2", async (col) => {
    await assert.rejects(col.configure(readConsistency("local_one")), (e) => e.status === 400);
  });
});

test("options are pure", () => {
  const plain = document("a", [1]);
  const sale = tagged("sale")(plain);
  assert.deepEqual([plain.tags, sale.tags], [[], ["sale"]]);
  const lamp = values({ title: "Lamp" })(plain);
  assert.deepEqual([plain.columns, values({ price: 1 })(lamp).columns], [undefined, { title: "Lamp", price: 1 }]);
  assert.deepEqual(lamp.columns, { title: "Lamp" });
  const search = match("a", "x")({ tags: [] });
  assert.equal(match("b", "y")(search).matches.length, 2);
  assert.equal(search.matches.length, 1);
});
