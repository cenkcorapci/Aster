// Checked by the compiler and never run: what the types must accept and refuse.
import {
  type Change,
  type Collection,
  type CollectionInfo,
  type Document,
  type Hit,
  type Metric,
  type Search,
  type Settings,
  type Vector,
  connect,
  document,
  efSearch,
  encoding,
  fields,
  fusion,
  hnswM,
  index,
  ivfLists,
  ivfProbes,
  like,
  maxVectors,
  metadata,
  minScore,
  offset,
  probes,
  tagged,
  topK,
  weights,
  writtenAt,
} from "../dist/index.js";

const aster = connect("http://127.0.0.1:8080");
const title = [1, 0];
const image = new Float32Array([1, 0, 0]);

// Forms of 1.6.0.
export const plain = async (vector: Vector): Promise<readonly Hit[]> => {
  const settings: Change<Settings>[] = [hnswM(32), maxVectors(10), efSearch(64)];
  const metric: Metric = "l2";
  const col: Collection = await aster.createCollection("a", 2, metric, ...settings);
  await aster.createCollection("a", 2);
  const doc: Document = { id: "a", vector: [1, 0], tags: [], metadata: "" };
  await Promise.all([doc, document("b", vector, tagged("x"), metadata("m"), writtenAt(1))].map(col.upsert));
  const info: CollectionInfo = await col.configure(maxVectors(1), efSearch(128));
  const same: Metric = info.metric;
  await aster.createCollection("copy", info.dimension, same);

  const five: Change<Search> = topK(5);
  const options: Change<Search>[] = [five, tagged("x"), efSearch(64)];
  const mixed = [topK(5), tagged("x"), efSearch(64)];
  const near = (v: Vector, ...o: Change<Search>[]) => col.search(v, ...o);
  const find: (v: Vector, ...o: Change<Search>[]) => Promise<readonly Hit[]> = col.search;
  const [first]: Parameters<Collection["search"]> = [vector];
  await find(first, (search) => ({ ...search, topK: search.vector.length }));
  await near(image, ...options);
  return col.search(doc.vector, ...mixed);
};

export const named = async (): Promise<number | undefined> => {
  const col = await aster.createCollection(
    "shop",
    { title: { dimension: 2 }, image: { dimension: 3, metric: "l1", index: "ivf", encoding: "int8", ivfLists: 4 } },
    maxVectors(10), efSearch(90), ivfProbes(5));
  await aster.createCollection("flat", 2, "hamming", index("flat"), encoding("bits"), ivfLists(2));
  await col.upsert(document("a", { title, image }, tagged("x")));
  await col.search([1, 0], offset(5), minScore(0.5), probes(3));
  await col.search(like("a"), fields("image"), weights({ image: 2 }), fusion("score"), topK(5), tagged("x"));
  const [hit] = await col.search({ title, image }, weights({ title: 2 }), fusion("rank"), efSearch(9), offset(1));
  return hit?.scores?.title ?? (await col.info()).vectors?.image?.dimension;
};

export const refused = (col: Collection) => {
  // @ts-expect-error weights need named vectors
  col.search([1, 0], weights({ title: 2 }));
  // @ts-expect-error so does a fusion
  col.search([1, 0], fusion("score"));
  // @ts-expect-error fields go with like
  col.search({ title }, fields("title"));
  // @ts-expect-error one target only
  col.search({ like: "a", title });
  // @ts-expect-error an id needs like()
  col.search("a");
  // @ts-expect-error a search option on a document
  document("a", title, topK(5));
  // @ts-expect-error a setting on a search
  col.search(title, maxVectors(5));
  // @ts-expect-error unknown metric
  aster.createCollection("a", 2, "euclid");
  // @ts-expect-error unknown fusion
  fusion("sum");
  // @ts-expect-error a named vector needs a dimension
  aster.createCollection("a", { title: { metric: "l2" } });
  // @ts-expect-error each named vector has its own metric
  aster.createCollection("a", { title: { dimension: 2 } }, "l2");
  // @ts-expect-error and its own index
  aster.createCollection("a", { title: { dimension: 2 } }, index("flat"));
  // @ts-expect-error and its own encoding
  aster.createCollection("a", { title: { dimension: 2 } }, encoding("int8"));
};
