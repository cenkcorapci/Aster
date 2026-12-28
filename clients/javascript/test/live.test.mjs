// Needs a running server: ASTER_URL=http://127.0.0.1:8080 npm test
import assert from "node:assert/strict";
import test from "node:test";
import { AsterClient, AsterError } from "../dist/index.js";

const url = process.env.ASTER_URL;

test("live server", { skip: !url && "ASTER_URL not set" }, async () => {
  const client = new AsterClient({ url });
  await client.health();
  const col = await client.createCollection("js-client", { dimension: 2, metric: "l2" });
  try {
    await col.upsert({ id: "a b", vector: new Float32Array([1, 0]), tags: ["x"], metadata: 'say "hi"' });
    await col.upsertBatch([{ id: "b", vector: [0, 1] }, { id: "c", vector: [5, 5] }]);
    const doc = await col.get("a b");
    assert.deepEqual([doc.vector, doc.tags, doc.metadata], [[1, 0], ["x"], 'say "hi"']);
    assert.deepEqual((await col.search([0, 0.9], { topK: 2 })).map((h) => h.id), ["b", "a b"]);
    assert.deepEqual((await col.search([0, 1], { tags: ["x"] })).map((h) => h.id), ["a b"]);
    await col.flush();
    await col.delete("b");
    assert.equal(await col.get("b"), null);
    await assert.rejects(col.upsert({ id: "bad", vector: [1] }), AsterError);
  } finally {
    await col.drop();
  }
});
