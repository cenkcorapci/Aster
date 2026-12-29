// Checked by the compiler and never run: what the types must accept and refuse.
import {
  type Change,
  type Collection,
  type CollectionInfo,
  type ColumnValue,
  type Conditions,
  type Document,
  type Group,
  type Hit,
  type Hits,
  type Metric,
  type Search,
  type Settings,
  type Sparse,
  type Vector,
  aggregate,
  candidates,
  columns,
  connect,
  document,
  efSearch,
  encoding,
  fields,
  fusion,
  groupBy,
  hnswM,
  index,
  ivfLists,
  ivfProbes,
  like,
  match,
  maxVectors,
  metadata,
  minScore,
  offset,
  probes,
  readConsistency,
  replicationFactor,
  select,
  sort,
  sparse,
  tagged,
  topK,
  ttlSeconds,
  values,
  virtualNodes,
  weight,
  weights,
  where,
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

export const withColumns = async (): Promise<readonly Group[]> => {
  const aster = connect("http://127.0.0.1:8080", { name: "types" });
  const col = await aster.createCollection(
    "c", 2, "l2",
    columns({
      title: { type: "string", search: true, stemmer: "english", stopwords: ["_english_", "inc"], minLength: 2 },
      price: "float", stock: { type: "int" }, terms: "sparse", extra: "json",
    }),
    ttlSeconds(60), virtualNodes(4), replicationFactor(3), readConsistency("one"));
  await aster.createCollection("shop", { title: { dimension: 2 } }, columns({ price: "float" }), ttlSeconds(5));
  const texts = await aster.createCollection("t", columns({ body: { type: "text", search: true } }), maxVectors(5));
  await texts.upsert(document("a", values({ body: "x" }), tagged("t")));

  const terms: Sparse = sparse([1, 2], new Float32Array([0.5, 1]));
  const stock: ColumnValue = 2n ** 60n;
  await col.upsert(document("a", title, ttlSeconds(0), values({ stock, terms, extra: { a: [1n, null] }, price: undefined })));
  const doc = await col.get("a");
  if (doc) await col.upsert(doc);
  const expiry: number | undefined = doc?.expiresAt;

  const cheap: Conditions = { price: { gte: 1, lt: 60, notIn: [5] }, title: { prefix: "L" }, stock: [1, 2n], extra: null };
  const words = match("title", "desk lamp", { all: true, weight: 2 });
  await texts.search(match("body", "x"), topK(5), tagged("x"), offset(1));
  await col.search(title, words, weight(0.5), fusion("score"), select("*"));
  await col.search({ title }, words, match("terms", terms), where(cheap));
  await col.search(like("a"), words, weight(2), where(cheap, { title: null }));
  const hits: Hits = await col.search(
    title, candidates(100), sort("-price", "score"), groupBy("title", 2),
    aggregate({ n: "count", cheapest: { min: "price" } }));
  const price: ColumnValue | undefined = hits[0]?.columns?.price;

  const info = await col.configure(ttlSeconds(expiry ?? 5), ivfProbes(3), efSearch(5));
  const column = info.columns?.title;
  const tokenizer = column?.search ? column.tokenizer : price;
  const [query] = await aster.queries("types");
  if (query && tokenizer) await aster.stopQuery(query.id);
  const stopped: number = await aster.stopQueries("types");
  return hits.groups.slice(stopped);
};

export const refused = (col: Collection) => {
  // @ts-expect-error weights need named vectors
  col.search([1, 0], weights({ title: 2 }));
  // @ts-expect-error and a weight an unnamed one
  col.search({ title }, weight(2));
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
  // @ts-expect-error replication is fixed when a collection is created
  col.configure(replicationFactor(3));
  // @ts-expect-error so are consistency
  col.configure(readConsistency("one"));
  // @ts-expect-error columns
  col.configure(columns({ a: "int" }));
  // @ts-expect-error and the index
  col.configure(hnswM(5));
  // @ts-expect-error a collection needs vectors or columns
  aster.createCollection("a");
  // @ts-expect-error unknown type of column
  columns({ a: "varchar" });
  // @ts-expect-error only strings and texts are searched for words
  columns({ a: { type: "int", search: true } });
  // @ts-expect-error a stemmer needs search
  columns({ a: { type: "string", stemmer: "english" } });
  // @ts-expect-error undefined is no condition
  where({ price: undefined });
  // @ts-expect-error unknown operator
  where({ price: { like: 5 } });
  // @ts-expect-error unknown function
  aggregate({ n: { median: "price" } });
  // @ts-expect-error values belong to documents
  col.search(title, values({ price: 5 }));
  // @ts-expect-error a condition on a document
  document("a", title, where({ price: 5 }));
  // @ts-expect-error a time to live on a search
  col.search(title, ttlSeconds(5));
};
