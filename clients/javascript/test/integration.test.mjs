// Against a running server: ASTER_URL=http://127.0.0.1:8080 npm test
// With ASTER_AUTH_URL and ASTER_AUTH_KEY also against one that needs a key.
import assert from "node:assert/strict";
import test from "node:test";
import { AsterError, connect, document, efSearch, metadata, tagged, topK, writtenAt } from "../dist/index.js";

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

test("options are pure", () => {
  const plain = document("a", [1]);
  const sale = tagged("sale")(plain);
  assert.deepEqual([plain.tags, sale.tags], [[], ["sale"]]);
});
