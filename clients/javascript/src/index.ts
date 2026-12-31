/**
 * Functional client for the Aster vector database, over the HTTP JSON API with
 * the built-in `fetch`. No dependencies.
 *
 * Values are plain immutable objects; options are functions that compose.
 *
 * ```ts
 * import { connect, document, tagged, topK } from "@asterdb/client";
 *
 * const aster = connect("http://127.0.0.1:8080");
 * const products = await aster.createCollection("products", 3);
 *
 * await products.upsert(document("sku-1", [0.1, 0.2, 0.3], tagged("sale")));
 * const hits = await products.search([0.1, 0.2, 0.3], topK(5), tagged("sale"));
 * ```
 */

/** Any iterable of numbers: `number[]`, `Float32Array`, ... */
export type Vector = Iterable<number>;

/** One vector for each name: `{ title: [0.1, 0.2], image: [0.3, 0.4] }`. */
export type NamedVectors = Readonly<Record<string, Vector>>;

/** How vectors are compared. `hamming` and `jaccard` take vectors of only 0 and 1. */
export type Metric = "cosine" | "l2" | "dot" | "l1" | "hamming" | "jaccard";

/**
 * How vectors are searched: `hnsw` is the fastest, `ivf` needs less memory, and
 * `flat` is exact because it reads every vector.
 */
export type Index = "hnsw" | "ivf" | "flat";

/**
 * How vectors are stored: `float32` is exact, the next three are each smaller and
 * less precise. `hamming` and `jaccard` always use `bits`.
 */
export type Encoding = "float32" | "float16" | "int10" | "int8" | "binary" | "bits";

/**
 * How the scores of several vectors become one: `rank` by the position in each,
 * `score` by the mean of the scores.
 */
export type Fusion = "rank" | "score";

/** How many replicas in a cluster a request waits for. */
export type Consistency = "one" | "quorum" | "all" | "local_one" | "local_quorum" | "each_quorum";

/**
 * What a column holds: `int` has 64 bits, `bignumber` is an exact decimal of up to
 * 100 digits, `string` has up to 256 characters and `text` up to 2,000.
 */
export type ColumnType = "int" | "float" | "bignumber" | "string" | "text" | "json" | "sparse";

/** Anything that JSON can say. A `bigint` is written with all its digits. */
export type Json =
  | string
  | number
  | bigint
  | boolean
  | null
  | readonly Json[]
  | { readonly [key: string]: Json };

/** A sparse vector: `values[i]` is the weight of the dimension `indices[i]`. See `sparse`. */
export interface Sparse {
  readonly indices: readonly number[];
  readonly values: readonly number[];
}

/**
 * A value of a column. Integers beyond 2^53, where a `number` is not exact, are read as
 * `bigint`, in `float` columns too; write them as `bigint`. A `bignumber` is written as
 * string, `bigint` or `number`, and read as string.
 */
export type ColumnValue = Json | Sparse;

/** A value that can be compared, sorted and grouped by. */
export type Scalar = string | number | bigint;

/** A pure function from a value to a changed copy. */
export type Change<T> = (value: T) => T;

export interface Document {
  readonly id: string;
  /** Empty if the document has named vectors. */
  readonly vector: readonly number[];
  readonly vectors?: Readonly<Record<string, readonly number[]>>;
  readonly tags: readonly string[];
  readonly metadata: string;
  /** Microseconds; the newest write wins. Undefined means now. */
  readonly timestamp?: number;
  /** Values by the name of the column. */
  readonly columns?: Readonly<Record<string, ColumnValue | undefined>>;
  /** The document vanishes after this time; 0 is never. Undefined is up to the collection. */
  readonly ttlSeconds?: number;
  /** When it vanishes, in microseconds. Only in documents that were read, and not written. */
  readonly expiresAt?: number;
}

/** What a value has to be. All that are given must hold. */
export interface Operators {
  readonly eq?: Scalar | null;
  readonly ne?: Scalar | null;
  readonly lt?: Scalar;
  readonly lte?: Scalar;
  readonly gt?: Scalar;
  readonly gte?: Scalar;
  readonly in?: readonly Scalar[];
  readonly notIn?: readonly Scalar[];
  /** For strings and texts. */
  readonly prefix?: string;
  /** For strings and texts. */
  readonly contains?: string;
}

/**
 * Conditions by the name of the column, which must all hold: a value, a list of which
 * any will do, `null` for a missing one, or operators.
 */
export type Conditions = Readonly<Record<string, Scalar | null | readonly Scalar[] | Operators>>;

/** A number for each group: how many there are, or something of a column. */
export type Aggregate =
  | "count"
  | { readonly count: string }
  | { readonly min: string }
  | { readonly max: string }
  | { readonly sum: string }
  | { readonly avg: string };

export interface MatchOptions {
  /** How much it counts beside other vectors and matches. Default 1. */
  readonly weight?: number;
  /** Only documents with every word. */
  readonly all?: boolean;
}

interface Match extends MatchOptions {
  readonly column: string;
  readonly text?: string;
  readonly sparse?: Sparse;
}

interface SearchOptions {
  readonly topK?: number;
  readonly efSearch?: number;
  readonly probes?: number;
  readonly offset?: number;
  readonly minScore?: number;
  readonly tags: readonly string[];
  readonly fastTags?: boolean;
  readonly fusion?: Fusion;
  readonly matches?: readonly Match[];
  /** The columns that hits have. */
  readonly columns?: readonly string[];
  readonly candidates?: number;
  /** Alternatives, of which one must hold. */
  readonly where?: readonly Conditions[];
  readonly sort?: readonly string[];
  readonly groupBy?: string;
  readonly groupSize?: number;
  readonly aggregate?: Readonly<Record<string, Aggregate>>;
}

interface CombinedSearchOptions extends SearchOptions {
  readonly weights?: Readonly<Record<string, number>>;
}

/** A search near one vector. */
export interface Search extends SearchOptions {
  readonly vector: readonly number[];
  readonly weight?: number;
}

/** A search in columns only, with `match`. */
export interface ColumnSearch extends SearchOptions {
  readonly vector?: undefined;
}

/** A search near one or more named vectors. */
export interface NamedSearch extends CombinedSearchOptions {
  readonly vectors: Readonly<Record<string, readonly number[]>>;
}

/** The id of a stored document to search near, from `like`. */
export interface Like {
  readonly like: string;
}

/** A search near a stored document. */
export interface LikeSearch extends CombinedSearchOptions, Like {
  readonly fields?: readonly string[];
  readonly weight?: number;
}

/** An option for searches with several vectors. */
export type CombinedSearchChange = Change<NamedSearch> & Change<LikeSearch>;

/** An option for every search. */
export type SearchChange = Change<Search> & Change<ColumnSearch> & CombinedSearchChange;

interface GraphAndListSettings {
  /** Links per node of the search graph. Fixed once the collection exists. Default 16. */
  readonly hnswM?: number;
  /** Effort of building the graph. Fixed once the collection exists. Default 128. */
  readonly hnswEfConstruction?: number;
  /** `efSearch` of searches that give none. Default 64. */
  readonly efSearch?: number;
  /**
   * Lists per segment of an `ivf` index. Fixed once the collection exists. Default
   * the square root of the number of vectors.
   */
  readonly ivfLists?: number;
  /** `probes` of searches that give none. Default a tenth of the lists, at least 8. */
  readonly ivfProbes?: number;
}

/** A column whose words are not searched. */
export interface PlainColumn {
  readonly type: ColumnType;
  readonly search?: false;
}

/** A column whose words `match` finds, and what a word is. */
export interface SearchableColumn {
  readonly type: "string" | "text";
  readonly search: true;
  /** `prefix` also finds words by how they begin. Default `word`. */
  readonly tokenizer?: "word" | "whitespace" | "prefix";
  /** `english`: lamps finds lamp. Default `none`. */
  readonly stemmer?: "none" | "english";
  /** Words to ignore. In a list, `_english_` stands for the built-in one. */
  readonly stopwords?: "english" | readonly string[];
  /** Default true. */
  readonly lowercase?: boolean;
  /** Default true: café is cafe. */
  readonly foldAccents?: boolean;
  /** I and İ are the capitals of ı and i. */
  readonly turkish?: boolean;
  /** Shorter words are ignored. Default 1. */
  readonly minLength?: number;
  /** Longer words are ignored. Default 40. */
  readonly maxLength?: number;
  /** How much of a word `prefix` needs. Default 2. */
  readonly minPrefix?: number;
  /** How much of a word `prefix` indexes. Default 12. */
  readonly maxPrefix?: number;
  /** BM25: how much repeated words count. Default 1.2. */
  readonly k1?: number;
  /** BM25: how much long texts are held back. Default 0.75. */
  readonly b?: number;
}

export type ColumnConfig = PlainColumn | SearchableColumn;

interface SharedSettings extends GraphAndListSettings {
  /** Fixed once the collection exists. */
  readonly columns?: Readonly<Record<string, ColumnType | ColumnConfig>>;
  /** Documents vanish after this time, unless they say otherwise; 0 is never. */
  readonly ttlSeconds?: number;
  /**
   * Parts of the collection, 1 to 64, that each find their own nodes in a cluster.
   * Default 1. Changing this starts a resize.
   */
  readonly virtualNodes?: number;
  readonly maxVectors?: number;
  /** Memory for writes that are not on disk yet. */
  readonly memoryBudgetBytes?: number;
  /** Searches per second. */
  readonly maxQps?: number;
  /** Size of the vectors: count x dimension x 4 bytes. */
  readonly storageQuotaBytes?: number;
  /** In a cluster: how many nodes have a copy. Default that of the server, normally 3. */
  readonly replicationFactor?: number;
  /** Copy counts by data center. Configure with an empty object to clear the policy. */
  readonly datacenters?: Readonly<Record<string, number>>;
  /** In a cluster: how many copies a write waits for. Default `quorum`. */
  readonly writeConsistency?: Consistency;
  /** In a cluster: how many copies a read or a search asks. Default `quorum`. */
  readonly readConsistency?: Consistency;
}

/** Settings of a collection. Limits default to 0, which means unlimited. */
export interface Settings extends SharedSettings {
  /** Fixed once the collection exists. Default `hnsw`. */
  readonly index?: Index;
  /** Fixed once the collection exists. Default `float32`. */
  readonly encoding?: Encoding;
}

/** Settings of a collection with named vectors, which have their own index and encoding. */
export interface NamedSettings extends SharedSettings {
  readonly index?: undefined;
  readonly encoding?: undefined;
}

type Changeable =
  | "efSearch"
  | "ivfProbes"
  | "maxVectors"
  | "memoryBudgetBytes"
  | "maxQps"
  | "storageQuotaBytes"
  | "ttlSeconds"
  | "virtualNodes"
  | "replicationFactor"
  | "datacenters"
  | "writeConsistency"
  | "readConsistency";

/** The settings that `configure` can change. The others are fixed once the collection exists. */
export type Configuration = Pick<Settings, Changeable> & {
  readonly [K in Exclude<keyof Settings, Changeable>]?: undefined;
};

/** A setting for every collection. */
export type SettingChange = Change<Settings> & Change<NamedSettings>;

/** A setting for every collection that can also be changed later. */
export type ConfigurationChange = SettingChange & Change<Configuration>;

/** A named vector of a collection. The `hnsw` and `ivf` settings default to the collection's. */
export interface VectorConfig extends GraphAndListSettings {
  readonly dimension: number;
  /** Default `cosine`. */
  readonly metric?: Metric;
  /** Default `hnsw`. */
  readonly index?: Index;
  /** Default `float32`. */
  readonly encoding?: Encoding;
}

/**
 * The configuration of a collection. Aster Cloud and servers before 1.6.0 leave
 * settings out.
 */
export interface CollectionInfo extends Settings {
  readonly name: string;
  /** Target part count while a resize is in progress. */
  readonly resizingTo?: number;
  /** With named vectors, their total. 0 without vectors. */
  readonly dimension: number;
  /** Undefined without vectors and with named ones: each has its own, in `vectors`. */
  readonly metric: Metric;
  /** The named vectors, if the collection has them. */
  readonly vectors?: Readonly<Record<string, VectorConfig>>;
  readonly columns?: Readonly<Record<string, ColumnConfig>>;
  /** In a cluster: the nodes that have a copy. */
  readonly replicas?: readonly string[];
  /** In a cluster: whether copies are being moved to other nodes. */
  readonly moving?: boolean;
}

/** A node of a cluster, as the node that was asked sees it. */
export interface ClusterNode {
  readonly id: string;
  readonly address: string;
  readonly datacenter?: string;
  readonly rack?: string;
  readonly state?: "joining" | "normal" | "leaving" | "removed";
  readonly voter?: boolean;
  readonly up: boolean;
  /** Whether it takes requests. */
  readonly ready: boolean;
  /** What is wrong, if anything. */
  readonly error?: string;
}

/** The state of a cluster. A single server is not `enabled` and has no nodes. */
export interface Cluster {
  readonly enabled: boolean;
  /** The node that answered. */
  readonly nodeId?: string;
  readonly nodes: readonly ClusterNode[];
  readonly epoch?: number;
  readonly settled?: boolean;
}

/** Aster Cloud reports only `vectors` and `segments`; the others are then 0. */
export interface CollectionStats {
  /** Includes deleted and replaced documents until they are compacted. */
  readonly vectors: number;
  readonly segments: number;
  /** Documents that are not in a segment yet. */
  readonly bufferedDocuments: number;
  readonly writeMemoryBytes: number;
  /** Segments above the number the server aims for. */
  readonly compactionBacklog: number;
  /** Whether segments will be merged once writes pause. */
  readonly mergePending: boolean;
}

/** Totals of a server. The operations are counted since it started. */
export interface Usage {
  readonly collections: number;
  readonly vectors: number;
  readonly upserts: number;
  readonly deletes: number;
  readonly searches: number;
  readonly gets: number;
}

export interface Hit {
  readonly id: string;
  /** Higher is better for every metric. */
  readonly score: number;
  /**
   * The score in each searched vector that the document has. Only in searches with
   * several vectors.
   */
  readonly scores?: Readonly<Record<string, number>>;
  /** Those that `select` asked for and the document has. */
  readonly columns?: Readonly<Record<string, ColumnValue>>;
}

/** Documents with the same value of the column in `groupBy`. */
export interface Group {
  /** `null` for documents without one, and without `groupBy`. */
  readonly value: Scalar | null;
  readonly hits: readonly Hit[];
  /** How many of the candidates are in the group, those that are not hits too. */
  readonly count: number;
  /** What `aggregate` asked for, of all of them. */
  readonly aggregates: Readonly<Record<string, Scalar | null>>;
}

/** The hits, best first, or one group after the other. */
export interface Hits extends ReadonlyArray<Hit> {
  /** With `groupBy` or `aggregate`, otherwise empty. A copy of the array does not have it. */
  readonly groups: readonly Group[];
}

/** A search that is running. */
export interface Query {
  readonly id: string;
  /** The `name` of the client that sent it. */
  readonly client: string;
  readonly collection: string;
  readonly operation: string;
  readonly runningMs: number;
}

export interface Config {
  readonly apiKey?: string;
  /** Who is asking, such as the name of your service: see `queries`. */
  readonly name?: string;
  /** Per request. Default 30,000. */
  readonly timeoutMs?: number;
  /**
   * Other addresses of the same server or cluster. The first of `url` and these
   * is used, and the rest are tried in order if a connection fails.
   */
  readonly urls?: readonly string[];
}

// The plain form is last: `Parameters<>` of an overloaded function looks there.
interface SearchFunction {
  (match: Change<ColumnSearch>, ...options: Change<ColumnSearch>[]): Promise<Hits>;
  (vectors: NamedVectors, ...options: Change<NamedSearch>[]): Promise<Hits>;
  (document: Like, ...options: Change<LikeSearch>[]): Promise<Hits>;
  (vector: Vector, ...options: Change<Search>[]): Promise<Hits>;
}

interface CreateDocument {
  (id: string, ...options: Change<Document>[]): Document;
  (id: string, vector: Vector | NamedVectors, ...options: Change<Document>[]): Document;
}

interface CreateCollection {
  (
    name: string,
    columns: Change<NamedSettings>,
    ...settings: Change<NamedSettings>[]
  ): Promise<Collection>;
  (
    name: string,
    vectors: Readonly<Record<string, VectorConfig>>,
    ...settings: Change<NamedSettings>[]
  ): Promise<Collection>;
  (
    name: string,
    dimension: number,
    metric?: Metric,
    ...settings: Change<Settings>[]
  ): Promise<Collection>;
}

/** A handle to one collection. Its functions can be passed around freely. */
export interface Collection {
  readonly name: string;
  /**
   * The same collection, whose reads, writes and searches wait for this many
   * replicas (server 1.8.0 or newer): `products.withConsistency("all").get("sku-1")`.
   * Without it, that is up to the settings of the collection.
   */
  readonly withConsistency: (level: Consistency) => Collection;
  /** Inserts or replaces one document. */
  readonly upsert: (document: Document) => Promise<void>;
  /**
   * Writes many documents in one request (server 1.2.0 or newer). Limited to
   * 16 MiB and 10,000 documents with distinct ids.
   */
  readonly upsertAll: (documents: Iterable<Document>) => Promise<void>;
  /** The document, or undefined if there is none. */
  readonly get: (id: string) => Promise<Document | undefined>;
  readonly remove: (id: string) => Promise<void>;
  /**
   * The nearest documents, best first. Searches near a vector, near named vectors
   * as in `search({ title, image }, weights({ title: 2 }))`, or near a stored
   * document as in `search(like("sku-1"), topK(5))`. Words in columns are found alone,
   * `search(match("title", "desk lamp"))`, or together: `search(vector, match("title", "lamp"))`.
   */
  readonly search: SearchFunction;
  readonly info: () => Promise<CollectionInfo>;
  /**
   * Changes settings of the running collection (server 1.6.0 or newer), such as
   * `configure(maxVectors(1_000_000), efSearch(128))`. The others stay as they
   * are. Indexes and columns are fixed. Resolves to the new configuration.
   */
  readonly configure: (...changes: Change<Configuration>[]) => Promise<CollectionInfo>;
  readonly stats: () => Promise<CollectionStats>;
  /**
   * Merges all segments and reclaims the space of deleted documents. Flush first
   * to include recent ones. Raise `timeoutMs` for large collections; after a
   * timeout the server still finishes the work.
   */
  readonly compact: () => Promise<void>;
  /** Seals recent writes and waits for their index. */
  readonly flush: () => Promise<void>;
  /** Deletes the collection and its data. */
  readonly drop: () => Promise<void>;
}

export interface Aster {
  /** Resolves when the server answers. */
  readonly health: () => Promise<void>;
  /**
   * Creates a collection, or returns the existing one of that name unchanged:
   * `createCollection("products", 384, "cosine", hnswM(32), maxVectors(1_000_000))`.
   * For several vectors per document, name them:
   * `createCollection("shop", { title: { dimension: 384 }, image: { dimension: 512, metric: "l2" } })`.
   * With columns it needs no vectors:
   * `createCollection("texts", columns({ body: { type: "text", search: true } }))`.
   */
  readonly createCollection: CreateCollection;
  readonly listCollections: () => Promise<readonly CollectionInfo[]>;
  readonly usage: () => Promise<Usage>;
  /** The nodes of the cluster and their state (server 1.8.0 or newer). */
  readonly cluster: () => Promise<Cluster>;
  /** Starts removing a node. Force skips draining the node first. */
  readonly removeNode: (id: string, force?: boolean) => Promise<void>;
  /**
   * The searches that are running, longest first (server 1.9.0 or newer). With a name,
   * only those of clients with that `name`.
   */
  readonly queries: (name?: string) => Promise<readonly Query[]>;
  /** Stops one of `queries`: it is rejected with status 499. */
  readonly stopQuery: (id: string) => Promise<void>;
  /** Stops all searches of the clients with this `name`. Resolves to how many. */
  readonly stopQueries: (name: string) => Promise<number>;
  /** Flushes every collection, for example before a shutdown. Resolves to how many. */
  readonly flushAll: () => Promise<number>;
  /** Raw Prometheus text from `/metrics`. */
  readonly metrics: () => Promise<string>;
  /** A handle; performs no I/O. */
  readonly collection: (name: string) => Collection;
}

/** A failed request. `status` is the HTTP status. */
export class AsterError extends Error {
  readonly name = "AsterError";
  constructor(readonly status: number, message: string) {
    super(message);
  }
}

const applyAll = <T>(value: T, changes: readonly Change<T>[]): T =>
  changes.reduce((v, change) => change(v), value);

const mapValues = <T, U>(
  values: Readonly<Record<string, T>>,
  change: (value: T) => U,
): Record<string, U> =>
  Object.fromEntries(Object.entries(values).map(([key, value]) => [key, change(value)]));

const isVector = (value: object): value is Vector => Symbol.iterator in value;

const arrays = (vectors: NamedVectors) => mapValues<Vector, number[]>(vectors, (v) => Array.from(v));

/**
 * Builds a document: `document("sku-1", vector, tagged("sale"), metadata("Lamp"))`,
 * with named vectors `document("sku-1", { title, image })`, or without a vector
 * `document("sku-1", values({ title: "Lamp" }))`.
 */
export const document: CreateDocument = (
  id: string,
  vector?: Vector | NamedVectors | Change<Document>,
  ...options: Change<Document>[]
): Document => {
  const empty: Document = { id, vector: [], tags: [], metadata: "" };
  if (vector === undefined) return applyAll(empty, options);
  if (typeof vector === "function") return applyAll(empty, [vector, ...options]);
  return applyAll<Document>(
    { ...empty, ...(isVector(vector) ? { vector: Array.from(vector) } : { vectors: arrays(vector) }) },
    options,
  );
};

/** Values by the name of the column: `values({ price: 49.5, terms: sparse({ 17: 0.8 }) })`. */
export const values =
  (columns: Readonly<Record<string, ColumnValue | undefined>>): Change<Document> =>
  (doc) => ({ ...doc, columns: { ...doc.columns, ...columns } });

/**
 * A sparse vector, from weights by their index as in `sparse({ 17: 0.8, 4211: 0.3 })`, or
 * from two lists of the same length: `sparse(indices, weights)`.
 */
export const sparse: {
  (weights: Readonly<Record<number, number>>): Sparse;
  (indices: Iterable<number>, weights: Iterable<number>): Sparse;
} = (first: Readonly<Record<number, number>> | Iterable<number>, weights?: Iterable<number>) =>
  weights
    ? { indices: Array.from(first as Iterable<number>), values: Array.from(weights) }
    : { indices: Object.keys(first).map(Number), values: Object.values(first) };

/**
 * On a document, the time after which it vanishes; 0 is never. On a collection, that of
 * documents that do not say. Rounded up to whole seconds.
 */
export const ttlSeconds =
  (seconds: number) =>
  <T extends { readonly ttlSeconds?: number }>(value: T): T => ({ ...value, ttlSeconds: seconds });

/** On a document, adds tags. On a search, keeps only documents with all of them. */
export const tagged =
  (...tags: string[]) =>
  <T extends { readonly tags: readonly string[] }>(value: T): T => ({
    ...value,
    tags: [...value.tags, ...tags],
  });

/** Free text stored with a document. */
export const metadata =
  (text: string): Change<Document> =>
  (doc) => ({ ...doc, metadata: text });

/** Microseconds; the newest write of a document wins. */
export const writtenAt =
  (timestamp: number): Change<Document> =>
  (doc) => ({ ...doc, timestamp });

/** Searches near the stored document with this id, which is not among the hits. */
export const like = (id: string): Like => ({ like: id });

const searchOption =
  <K extends keyof SearchOptions>(key: K) =>
  (value: NonNullable<SearchOptions[K]>): SearchChange =>
  <T extends SearchOptions>(search: T): T => ({ ...search, [key]: value });

/** How many documents to return. Default 10. */
export const topK = searchOption("topK");
/** Leaves out this many of the best, to get the next page. */
export const offset = searchOption("offset");
/** Only documents that score at least this much. */
export const minScore = searchOption("minScore");
/**
 * With `tagged`: whether the `hnsw` index may be used where that is faster (server 1.10.0
 * or newer). That is when many documents carry the tags. Like a search without tags it may
 * then miss one; the default is exact.
 */
export const fastTags = (on = true): SearchChange => searchOption("fastTags")(on);
/** Same as `efSearch` for `ivf` indexes: how many lists to read. */
export const probes = searchOption("probes");

/** How much each named vector counts: `weights({ title: 2 })`. Default 1. */
export const weights =
  (values: Readonly<Record<string, number>>): CombinedSearchChange =>
  <T extends CombinedSearchOptions>(search: T): T => ({ ...search, weights: values });

/** How the scores of several vectors and matches become one. Default `rank`. */
export const fusion = searchOption("fusion");

/** How much an unnamed vector counts beside what is matched. Default 1. */
export const weight =
  (value: number): Change<Search> & Change<LikeSearch> =>
  <T extends { readonly weight?: number }>(search: T): T => ({ ...search, weight: value });

/**
 * Searches a column made with `search: true` for the words of a text, or a sparse one for
 * a sparse vector: `match("title", "desk lamp", { all: true })`. Alone, or added to another
 * search. Several are combined like several vectors.
 */
export const match =
  (column: string, what: string | Sparse, options: MatchOptions = {}): SearchChange =>
  <T extends SearchOptions>(search: T): T => ({
    ...search,
    matches: [
      ...(search.matches ?? []),
      { ...options, column, ...(typeof what === "string" ? { text: what } : { sparse: what }) },
    ],
  });

/** The columns that hits have; `select("*")` for all. */
export const select = (...columns: string[]): SearchChange => searchOption("columns")(columns);

/**
 * How many of the best `where`, `sort`, `groupBy` and `aggregate` look at, up to 10,000.
 * Without it, the server looks further until there are enough.
 */
export const candidates = searchOption("candidates");

/**
 * Only documents with these values:
 * `where({ price: { lt: 60 }, brand: ["acme", "other"], sold: null })`. Several objects are
 * alternatives, of which one must hold. A second `where` replaces the first.
 */
export const where = (...anyOf: Conditions[]): SearchChange => searchOption("where")(anyOf);

/**
 * By columns instead of the score: `sort("price")`, `sort("-price")` for the highest
 * first, `sort("brand", "score")`.
 */
export const sort = (...keys: string[]): SearchChange => searchOption("sort")(keys);

/**
 * At most `size` documents with the same value of a column, for example to show every
 * product once. `topK` and `offset` then count groups, which are in the `groups` of the hits.
 */
export const groupBy =
  (column: string, size?: number): SearchChange =>
  <T extends SearchOptions>(search: T): T => ({ ...search, groupBy: column, groupSize: size });

/**
 * Numbers of each group, or of all candidates without `groupBy`:
 * `aggregate({ offers: "count", cheapest: { min: "price" } })`.
 */
export const aggregate = searchOption("aggregate");

/** With `like`: the named vectors to compare. Default all that the document has. */
export const fields =
  (...names: string[]): Change<LikeSearch> =>
  (search) => ({ ...search, fields: names });

/**
 * Higher finds more of the true neighbours and takes longer. On a collection, for
 * the searches that give none.
 */
export const efSearch =
  (ef: number) =>
  <T extends { readonly efSearch?: number }>(value: T): T => ({ ...value, efSearch: ef });

const setting =
  <K extends keyof SharedSettings>(key: K) =>
  (value: NonNullable<SharedSettings[K]>): SettingChange =>
  <T extends SharedSettings>(settings: T): T => ({ ...settings, [key]: value });

const changeable =
  <K extends Changeable>(key: K) =>
  (value: NonNullable<Settings[K]>): ConfigurationChange =>
  <T extends Pick<Settings, Changeable>>(settings: T): T => ({ ...settings, [key]: value });

/**
 * Typed values that documents can have, for `createCollection`:
 * `columns({ title: { type: "string", search: true }, price: "float" })`.
 */
export const columns = setting("columns");
/** Parts of a collection that each find their own nodes in a cluster. */
export const virtualNodes = changeable("virtualNodes");

/** How vectors are searched, for `createCollection`. Default `hnsw`. */
export const index =
  (kind: Index): Change<Settings> =>
  (settings) => ({ ...settings, index: kind });
/** How vectors are stored, for `createCollection`. Default `float32`. */
export const encoding =
  (kind: Encoding): Change<Settings> =>
  (settings) => ({ ...settings, encoding: kind });

/** Links per node of the search graph, for `createCollection`. Default 16. */
export const hnswM = setting("hnswM");
/** Effort of building the search graph, for `createCollection`. Default 128. */
export const hnswEfConstruction = setting("hnswEfConstruction");
/** Lists per segment of an `ivf` index, for `createCollection`. */
export const ivfLists = setting("ivfLists");
/** `probes` of searches that give none. */
export const ivfProbes = changeable("ivfProbes");
/** Most documents a collection may hold; 0 is unlimited. */
export const maxVectors = changeable("maxVectors");
/** Most memory for writes that are not on disk yet; 0 is unlimited. */
export const memoryBudgetBytes = changeable("memoryBudgetBytes");
/** Most searches per second; 0 is unlimited. */
export const maxQps = changeable("maxQps");
/** Largest size of the vectors, count x dimension x 4 bytes; 0 is unlimited. */
export const storageQuotaBytes = changeable("storageQuotaBytes");
/** In a cluster: how many nodes have a copy. */
export const replicationFactor = changeable("replicationFactor");
/** Copy counts by data center. */
export const datacenters = changeable("datacenters");
/** In a cluster: how many copies a write waits for. */
export const writeConsistency = changeable("writeConsistency");
/** In a cluster: how many copies a read or a search asks. */
export const readConsistency = changeable("readConsistency");

// What a collection and a named vector have in common.
const encodeConfig = (config: Omit<VectorConfig, "dimension">) => ({
  metric: config.metric,
  index: config.index,
  encoding: config.encoding,
  hnsw_m: config.hnswM,
  hnsw_ef_construction: config.hnswEfConstruction,
  hnsw_ef_search: config.efSearch,
  ivf_lists: config.ivfLists,
  ivf_probes: config.ivfProbes,
});

const renameKeys = (value: object, rename: (key: string) => string): any =>
  Object.fromEntries(Object.entries(value).map(([key, v]) => [rename(key), v]));
const snakeCase = (key: string) => key.replace(/[A-Z]/g, (c) => `_${c.toLowerCase()}`);
const camelCase = (key: string) => key.replace(/_([a-z])/g, (_, c) => c.toUpperCase());

// Rounds up, as 0 is forever.
const wholeSeconds = (ttl: number | undefined): number | undefined => {
  if (ttl === undefined) return undefined;
  if (!(ttl >= 0 && ttl < Infinity)) throw new RangeError(`not a time to live: ${ttl}`);
  return Math.ceil(ttl);
};

const encodeSettings = (settings: Settings | NamedSettings | Configuration) => ({
  ...encodeConfig(settings),
  columns:
    settings.columns &&
    mapValues<ColumnType | ColumnConfig, unknown>(settings.columns, (column) =>
      typeof column === "string" ? column : renameKeys(column, snakeCase)),
  ttl_seconds: wholeSeconds(settings.ttlSeconds),
  virtual_nodes: settings.virtualNodes,
  max_vectors: settings.maxVectors,
  memory_budget_bytes: settings.memoryBudgetBytes,
  max_qps: settings.maxQps,
  storage_quota_bytes: settings.storageQuotaBytes,
  replication_factor: settings.replicationFactor,
  datacenters: settings.datacenters,
  write_consistency: settings.writeConsistency,
  read_consistency: settings.readConsistency,
});

const withoutUndefined = <T extends object>(value: T): T =>
  Object.fromEntries(Object.entries(value).filter(([, v]) => v !== undefined)) as T;

const decodeConfig = (json: any): VectorConfig =>
  withoutUndefined({
    dimension: json.dimension,
    metric: json.metric,
    index: json.index,
    encoding: json.encoding,
    hnswM: json.hnsw_m,
    hnswEfConstruction: json.hnsw_ef_construction,
    efSearch: json.hnsw_ef_search,
    ivfLists: json.ivf_lists,
    ivfProbes: json.ivf_probes,
  });

const decodeInfo = (json: any): CollectionInfo =>
  withoutUndefined({
    name: json.name,
    ...decodeConfig(json),
    metric: json.metric,
    vectors: json.vectors && mapValues(json.vectors, decodeConfig),
    columns:
      json.columns &&
      mapValues<object, ColumnConfig>(json.columns, (column) => renameKeys(column, camelCase)),
    ttlSeconds: json.ttl_seconds,
    virtualNodes: json.virtual_nodes,
    resizingTo: json.resizing_to,
    maxVectors: json.max_vectors,
    memoryBudgetBytes: json.memory_budget_bytes,
    maxQps: json.max_qps,
    storageQuotaBytes: json.storage_quota_bytes,
    replicationFactor: json.replication_factor,
    datacenters: json.datacenters,
    writeConsistency: json.write_consistency,
    readConsistency: json.read_consistency,
    replicas: json.replicas,
    moving: json.moving,
  });

// Whether the quote at this place is part of a string, as in "say \"hi\"".
const isEscaped = (json: string, quote: number): boolean => {
  let start = quote;
  while (json[start - 1] === "\\") start--;
  return (quote - start) % 2 === 1;
};

// Changes the contents of all strings that are values, and what is between strings. (One
// regular expression for a whole string would overflow the stack for long ones.)
const rewriteJson = (
  json: string,
  changeString: (content: string) => string,
  changeRest: (text: string) => string,
): string => {
  const colon = /\s*:/y;
  const parts: string[] = [];
  let end = 0;
  for (let open = json.indexOf('"'); open >= 0; open = json.indexOf('"', end)) {
    let close = json.indexOf('"', open + 1);
    while (close >= 0 && isEscaped(json, close)) close = json.indexOf('"', close + 1);
    if (close < 0) break; // not JSON, as the parser will say
    parts.push(changeRest(json.slice(end, open)));
    end = colon.lastIndex = close + 1;
    const isKey = colon.test(json);
    parts.push(isKey ? json.slice(open, end) : changeString(json.slice(open + 1, close)));
  }
  return parts.join("") + changeRest(json.slice(end));
};

// JSON.parse and JSON.stringify cannot say bigint. The next two functions disguise them as
// strings for it: "n123" is the number 123, and every real string gets an "s" in front.
const stringify = (body: unknown): string => {
  try {
    return JSON.stringify(body);
  } catch (error) {
    if (!(error instanceof TypeError)) throw error; // it is one for a bigint
  }
  const disguised = JSON.stringify(body, (_, value) =>
    typeof value === "bigint" ? `n${value}` : typeof value === "string" ? `s${value}` : value);
  return rewriteJson(
    disguised,
    (content) => (content[0] === "n" ? content.slice(1) : `"${content.slice(1)}"`),
    (rest) => rest,
  );
};

// Whether there may be integers beyond 2^53. Timestamps of today are below.
const longNumber = /[^\d.](?:9\d{15}|\d{17})/;

/** Integers beyond 2^53, where a number is not exact, become bigint. */
const parseExact = (text: string): any => {
  if (!longNumber.test(text)) return JSON.parse(text);
  const disguised = rewriteJson(
    text,
    (content) => `"s${content}"`,
    (rest) =>
      rest.replace(/-?\d[\d.eE+-]*/g, (number) =>
        /^-?\d+$/.test(number) && !Number.isSafeInteger(Number(number)) ? `"n${number}"` : number),
  );
  return JSON.parse(disguised, (_, value) => {
    if (typeof value !== "string") return value;
    return value[0] === "n" ? BigInt(value.slice(1)) : value.slice(1);
  });
};

type Send = (
  method: string,
  path: string,
  body?: unknown,
  parse?: (text: string) => any,
) => Promise<any>;

// Headers take only characters of one byte: those of UTF-8.
const headerValue = (text: string) =>
  Array.from(new TextEncoder().encode(text), (byte) => String.fromCharCode(byte)).join("");

const sender =
  (bases: readonly string[], { apiKey, name, timeoutMs = 30_000 }: Config): Send =>
  async (method, path, body, parse = JSON.parse) => {
    let last: unknown;
    for (const base of bases) {
      let response: Response;
      try {
        response = await fetch(base + path, {
          method,
          headers: {
            ...(body !== undefined && { "Content-Type": "application/json" }),
            ...(apiKey && { "X-API-Key": apiKey }),
            ...(name && { "X-Aster-Client": headerValue(name) }),
          },
          body: body === undefined ? undefined : stringify(body),
          signal: AbortSignal.timeout(timeoutMs),
        });
      } catch (error) {
        last = error; // no answer: try the next address
        continue;
      }
      const text = await response.text();
      if (response.ok) return text ? parse(text) : {};
      throw new AsterError(response.status, errorMessage(text));
    }
    throw last;
  };

const errorMessage = (text: string): string => {
  try {
    const { error } = JSON.parse(text);
    return typeof error === "string" ? error : text;
  } catch {
    return text; // not from Aster, e.g. a proxy's error page
  }
};

const missingAsUndefined = (error: unknown): undefined => {
  if (error instanceof AsterError && error.status === 404) return undefined;
  throw error;
};

// JSON.stringify would write null, which is a missing value.
const refuseNaN = (value: unknown): void => {
  if (typeof value === "number" && !Number.isFinite(value)) {
    throw new RangeError(`${value} cannot be the value of a column`);
  }
  if (typeof value === "object" && value !== null) Object.values(value).forEach(refuseNaN);
};

// Metadata goes last; JSON.stringify drops undefined fields.
const encode = ({
  id,
  vector,
  vectors,
  tags,
  columns,
  ttlSeconds,
  timestamp,
  metadata,
}: Document) => ({
  id,
  vector: (vectors || columns) && !vector.length ? undefined : vector,
  vectors,
  tags,
  columns: (refuseNaN(columns), columns),
  ttl_seconds: wholeSeconds(ttlSeconds),
  timestamp,
  metadata,
});

// Only columns can have a bigint: a vector is numbers, however large.
const decodeDocument = ({ vector = [], vectors, expires_at, ...rest }: any): Document => ({
  ...rest,
  vector: vector.map(Number),
  ...(vectors && { vectors: mapValues<any[], number[]>(vectors, (v) => v.map(Number)) }),
  ...(expires_at !== undefined && { expiresAt: expires_at }),
});

type AnySearch = Search | NamedSearch | LikeSearch | ColumnSearch;

const isLike = (target: NamedVectors | Like): target is Like => typeof target.like === "string";

type Target = Vector | NamedVectors | Like | Change<ColumnSearch>;

const startSearch = (target: Target): AnySearch => {
  if (typeof target === "function") return target({ tags: [] });
  if (isVector(target)) return { vector: Array.from(target), tags: [] };
  return isLike(target) ? { ...target, tags: [] } : { vectors: arrays(target), tags: [] };
};

const encodeConditions = (conditions: Conditions) =>
  mapValues<Conditions[string], unknown>(conditions, (condition) => {
    refuseNaN(condition);
    const plain = typeof condition !== "object" || condition === null || Array.isArray(condition);
    const parts = plain ? [condition] : Object.values(condition);
    // It would be left out, and the search find more than it should.
    if (parts.includes(undefined)) throw new TypeError("undefined in a condition of where");
    return plain ? condition : renameKeys(condition, snakeCase);
  });

const encodeSearch = ({
  topK = 10,
  efSearch,
  minScore,
  tags,
  fastTags,
  matches,
  candidates,
  where,
  sort,
  groupBy,
  groupSize,
  aggregate,
  ...rest
}: AnySearch) => {
  const conditions = where?.map(encodeConditions);
  const refine = withoutUndefined({
    candidates,
    // The server refuses {}, but takes [] for no condition.
    where: conditions && (conditions.length > 1 ? conditions : conditions[0] ?? {}),
    sort,
    group_by: groupBy,
    group_size: groupSize,
    aggregate,
  });
  return {
    ...rest,
    match: matches,
    top_k: topK,
    ef_search: efSearch,
    min_score: minScore,
    tags: tags.length ? tags : undefined,
    fast_tags: fastTags,
    refine: Object.keys(refine).length ? refine : undefined,
  };
};

const decodeHits = (json: any): Hits => {
  const hits: Hit[] = json.hits.map((hit: any) => ({
    ...hit,
    score: Number(hit.score),
    ...(hit.scores && { scores: mapValues<any, number>(hit.scores, Number) }),
  }));
  let end = 0;
  const groups = (json.groups ?? []).map((group: any): Group => ({
    value: group.value ?? null,
    hits: hits.slice(end, (end += group.hits)),
    count: group.count,
    aggregates: group.aggregates ?? {},
  }));
  // Not enumerable: for whoever compares or prints it, this is a list of hits.
  return Object.defineProperty(hits, "groups", { value: groups }) as unknown as Hits;
};

const collectionOf = (send: Send, name: string, level?: Consistency): Collection => {
  const path = `/v1/collections/${encodeURIComponent(name)}`;
  const query = level ? `?consistency=${encodeURIComponent(level)}` : "";
  const doc = (id: string) => `${path}/docs/${encodeURIComponent(id)}${query}`;
  return Object.freeze({
    name,
    withConsistency: (other: Consistency) => collectionOf(send, name, other),
    upsert: async (document: Document) => {
      await send("PUT", doc(document.id), encode(document));
    },
    upsertAll: async (documents: Iterable<Document>) => {
      await send("POST", `${path}/docs${query}`, { docs: Array.from(documents, encode) });
    },
    get: (id: string) =>
      send("GET", doc(id), undefined, parseExact).then(decodeDocument, missingAsUndefined),
    remove: async (id: string) => {
      await send("DELETE", doc(id));
    },
    search: async (target: Target, ...options: Change<any>[]) => {
      const search = encodeSearch(applyAll<AnySearch>(startSearch(target), options));
      return decodeHits(await send("POST", `${path}/search${query}`, search, parseExact));
    },
    info: async () => decodeInfo(await send("GET", path)),
    configure: async (...changes: Change<Configuration>[]) =>
      decodeInfo(await send("PATCH", path, encodeSettings(applyAll<Configuration>({}, changes)))),
    stats: async () => {
      const json = await send("GET", `${path}/stats`);
      return {
        vectors: json.vectors_estimate,
        segments: json.segment_count,
        bufferedDocuments: json.memtable_rows ?? 0,
        writeMemoryBytes: json.write_memory_bytes ?? 0,
        compactionBacklog: json.compaction_backlog ?? 0,
        mergePending: json.idle_merge_pending ?? false,
      };
    },
    compact: async () => {
      await send("POST", `${path}/compact`);
    },
    flush: async () => {
      await send("POST", `${path}/flush`);
    },
    drop: async () => {
      await send("DELETE", path);
    },
  });
};

/**
 * A client for the server at `url`, such as "http://127.0.0.1:8080", or for
 * several addresses of a cluster. No I/O.
 */
export const connect = (url: string | readonly string[], config: Config = {}): Aster => {
  const given = typeof url === "string" ? [url, ...(config.urls ?? [])] : [...url, ...(config.urls ?? [])];
  const bases = given.map((one) => one.replace(/\/+$/, ""));
  if (!bases.length || bases.some((one) => !one)) throw new TypeError("connect needs a URL");
  const send = sender(bases, config);
  const collection = (name: string) => collectionOf(send, name);
  return Object.freeze({
    health: async () => {
      await send("GET", "/health");
    },
    createCollection: async (
      name: string,
      shape: number | Readonly<Record<string, VectorConfig>> | Change<NamedSettings>,
      ...rest: (Metric | undefined | Change<any>)[]
    ) => {
      const changes: Change<any>[] = [shape, ...rest].filter((r) => typeof r === "function");
      await send("PUT", `/v1/collections/${encodeURIComponent(name)}`, {
        ...encodeSettings(applyAll<Settings>({}, changes)),
        ...(typeof shape === "number"
          ? { dimension: shape, metric: rest[0] ?? "cosine" }
          : typeof shape === "object" && {
              vectors: mapValues(shape, (v) => ({ dimension: v.dimension, ...encodeConfig(v) })),
            }),
      });
      return collection(name);
    },
    listCollections: async () =>
      (await send("GET", "/v1/collections")).collections.map(decodeInfo),
    usage: async () => {
      const { vectors_estimate, collections, upserts, deletes, searches, gets } = await send(
        "GET",
        "/v1/usage",
      );
      return { collections, vectors: vectors_estimate, upserts, deletes, searches, gets };
    },
    cluster: async () => {
      const { enabled, node_id: nodeId, nodes = [], epoch, settled } = await send("GET", "/v1/cluster");
      return withoutUndefined({ enabled, nodeId, nodes, epoch, settled });
    },
    removeNode: async (id: string, force = false) => {
      const query = force ? "?force=true" : "";
      await send("DELETE", `/v1/cluster/nodes/${encodeURIComponent(id)}${query}`);
    },
    queries: async (name?: string) => {
      const filter = name === undefined ? "" : `?client=${encodeURIComponent(name)}`;
      const { queries } = await send("GET", `/v1/queries${filter}`);
      return queries.map((query: object) => renameKeys(query, camelCase));
    },
    stopQuery: async (id: string) => {
      await send("DELETE", `/v1/queries/${encodeURIComponent(id)}`);
    },
    stopQueries: async (name: string) =>
      (await send("DELETE", `/v1/queries?client=${encodeURIComponent(name)}`)).stopped,
    flushAll: async () => (await send("POST", "/v1/admin/drain")).collections_flushed,
    metrics: async () => send("GET", "/metrics", undefined, (text) => text),
    collection,
  });
};
