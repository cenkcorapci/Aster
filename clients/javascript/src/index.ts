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
export type Encoding = "float32" | "float16" | "int8" | "binary" | "bits";

/**
 * How the scores of several vectors become one: `rank` by the position in each,
 * `score` by the mean of the scores.
 */
export type Fusion = "rank" | "score";

/** How many replicas in a cluster a request waits for. */
export type Consistency = "one" | "quorum" | "all";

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
}

interface SearchOptions {
  readonly topK?: number;
  readonly efSearch?: number;
  readonly probes?: number;
  readonly offset?: number;
  readonly minScore?: number;
  readonly tags: readonly string[];
}

interface CombinedSearchOptions extends SearchOptions {
  readonly weights?: Readonly<Record<string, number>>;
  readonly fusion?: Fusion;
}

/** A search near one vector. */
export interface Search extends SearchOptions {
  readonly vector: readonly number[];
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
}

/** An option for searches with several vectors. */
export type CombinedSearchChange = Change<NamedSearch> & Change<LikeSearch>;

/** An option for every search. */
export type SearchChange = Change<Search> & CombinedSearchChange;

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

interface SharedSettings extends GraphAndListSettings {
  readonly maxVectors?: number;
  /** Memory for writes that are not on disk yet. */
  readonly memoryBudgetBytes?: number;
  /** Searches per second. */
  readonly maxQps?: number;
  /** Size of the vectors: count x dimension x 4 bytes. */
  readonly storageQuotaBytes?: number;
  /** In a cluster: how many nodes have a copy. Default that of the server, normally 3. */
  readonly replicationFactor?: number;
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

/** A setting for every collection. */
export type SettingChange = Change<Settings> & Change<NamedSettings>;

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
  /** With named vectors, their total. */
  readonly dimension: number;
  /** Undefined with named vectors: each has its own, in `vectors`. */
  readonly metric: Metric;
  /** The named vectors, if the collection has them. */
  readonly vectors?: Readonly<Record<string, VectorConfig>>;
  /** In a cluster: the nodes that have a copy. */
  readonly replicas?: readonly string[];
  /** In a cluster: whether copies are being moved to other nodes. */
  readonly moving?: boolean;
}

/** A node of a cluster, as the node that was asked sees it. */
export interface ClusterNode {
  readonly id: string;
  readonly address: string;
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
}

export interface Config {
  readonly apiKey?: string;
  /** Per request. Default 30,000. */
  readonly timeoutMs?: number;
}

// The plain form is last: `Parameters<>` of an overloaded function looks there.
interface SearchFunction {
  (vectors: NamedVectors, ...options: Change<NamedSearch>[]): Promise<readonly Hit[]>;
  (document: Like, ...options: Change<LikeSearch>[]): Promise<readonly Hit[]>;
  (vector: Vector, ...options: Change<Search>[]): Promise<readonly Hit[]>;
}

interface CreateCollection {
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
   * document as in `search(like("sku-1"), topK(5))`.
   */
  readonly search: SearchFunction;
  readonly info: () => Promise<CollectionInfo>;
  /**
   * Changes settings of the running collection (server 1.6.0 or newer), such as
   * `configure(maxVectors(1_000_000), efSearch(128))`. The others stay as they
   * are. Resolves to the new configuration.
   */
  readonly configure: (...changes: Change<Settings>[]) => Promise<CollectionInfo>;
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
   */
  readonly createCollection: CreateCollection;
  readonly listCollections: () => Promise<readonly CollectionInfo[]>;
  readonly usage: () => Promise<Usage>;
  /** The nodes of the cluster and their state (server 1.8.0 or newer). */
  readonly cluster: () => Promise<Cluster>;
  /** Flushes every collection, for example before a shutdown. Resolves to how many. */
  readonly flushAll: () => Promise<number>;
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
 * or with named vectors `document("sku-1", { title, image })`.
 */
export const document = (
  id: string,
  vector: Vector | NamedVectors,
  ...options: Change<Document>[]
): Document =>
  applyAll<Document>(
    {
      id,
      ...(isVector(vector) ? { vector: Array.from(vector) } : { vector: [], vectors: arrays(vector) }),
      tags: [],
      metadata: "",
    },
    options,
  );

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
/** Same as `efSearch` for `ivf` indexes: how many lists to read. */
export const probes = searchOption("probes");

/** How much each named vector counts: `weights({ title: 2 })`. Default 1. */
export const weights =
  (values: Readonly<Record<string, number>>): CombinedSearchChange =>
  <T extends CombinedSearchOptions>(search: T): T => ({ ...search, weights: values });

/** How the scores of several named vectors become one. Default `rank`. */
export const fusion =
  (method: Fusion): CombinedSearchChange =>
  <T extends CombinedSearchOptions>(search: T): T => ({ ...search, fusion: method });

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
export const ivfProbes = setting("ivfProbes");
/** Most documents a collection may hold; 0 is unlimited. */
export const maxVectors = setting("maxVectors");
/** Most memory for writes that are not on disk yet; 0 is unlimited. */
export const memoryBudgetBytes = setting("memoryBudgetBytes");
/** Most searches per second; 0 is unlimited. */
export const maxQps = setting("maxQps");
/** Largest size of the vectors, count x dimension x 4 bytes; 0 is unlimited. */
export const storageQuotaBytes = setting("storageQuotaBytes");
/** In a cluster: how many nodes have a copy. A change moves the data in the background. */
export const replicationFactor = setting("replicationFactor");
/** In a cluster: how many copies a write waits for. */
export const writeConsistency = setting("writeConsistency");
/** In a cluster: how many copies a read or a search asks. */
export const readConsistency = setting("readConsistency");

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

const encodeSettings = (settings: Settings | NamedSettings) => ({
  ...encodeConfig(settings),
  max_vectors: settings.maxVectors,
  memory_budget_bytes: settings.memoryBudgetBytes,
  max_qps: settings.maxQps,
  storage_quota_bytes: settings.storageQuotaBytes,
  replication_factor: settings.replicationFactor,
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
    maxVectors: json.max_vectors,
    memoryBudgetBytes: json.memory_budget_bytes,
    maxQps: json.max_qps,
    storageQuotaBytes: json.storage_quota_bytes,
    replicationFactor: json.replication_factor,
    writeConsistency: json.write_consistency,
    readConsistency: json.read_consistency,
    replicas: json.replicas,
    moving: json.moving,
  });

type Send = (method: string, path: string, body?: unknown) => Promise<any>;

const sender =
  (base: string, { apiKey, timeoutMs = 30_000 }: Config): Send =>
  async (method, path, body) => {
    const response = await fetch(base + path, {
      method,
      headers: {
        ...(body !== undefined && { "Content-Type": "application/json" }),
        ...(apiKey && { "X-API-Key": apiKey }),
      },
      body: body === undefined ? undefined : JSON.stringify(body),
      signal: AbortSignal.timeout(timeoutMs),
    });
    const text = await response.text();
    if (response.ok) return text ? JSON.parse(text) : {};
    throw new AsterError(response.status, errorMessage(text));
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

// Metadata goes last; JSON.stringify drops undefined fields.
const encode = ({ id, vector, vectors, tags, timestamp, metadata }: Document) => ({
  id,
  vector: vectors && !vector.length ? undefined : vector,
  vectors,
  tags,
  timestamp,
  metadata,
});

type AnySearch = Search | NamedSearch | LikeSearch;

const isLike = (target: NamedVectors | Like): target is Like => typeof target.like === "string";

const startSearch = (target: Vector | NamedVectors | Like): AnySearch => {
  if (isVector(target)) return { vector: Array.from(target), tags: [] };
  return isLike(target) ? { ...target, tags: [] } : { vectors: arrays(target), tags: [] };
};

const encodeSearch = ({ topK = 10, efSearch, minScore, tags, ...rest }: AnySearch) => ({
  ...rest,
  top_k: topK,
  ef_search: efSearch,
  min_score: minScore,
  tags: tags.length ? tags : undefined,
});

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
      send("GET", doc(id)).then((json) => ({ vector: [], ...json }), missingAsUndefined),
    remove: async (id: string) => {
      await send("DELETE", doc(id));
    },
    search: async (target: Vector | NamedVectors | Like, ...options: Change<any>[]) => {
      const search = applyAll<AnySearch>(startSearch(target), options);
      const { hits } = await send("POST", `${path}/search${query}`, encodeSearch(search));
      return hits;
    },
    info: async () => decodeInfo(await send("GET", path)),
    configure: async (...changes: Change<Settings>[]) =>
      decodeInfo(await send("PATCH", path, encodeSettings(applyAll<Settings>({}, changes)))),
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

/** A client for the server at `url`, such as "http://127.0.0.1:8080". No I/O. */
export const connect = (url: string, config: Config = {}): Aster => {
  const send = sender(url.replace(/\/+$/, ""), config);
  const collection = (name: string) => collectionOf(send, name);
  return Object.freeze({
    health: async () => {
      await send("GET", "/health");
    },
    createCollection: async (
      name: string,
      shape: number | Readonly<Record<string, VectorConfig>>,
      ...rest: (Metric | undefined | Change<any>)[]
    ) => {
      const changes = rest.filter((r) => typeof r === "function");
      await send("PUT", `/v1/collections/${encodeURIComponent(name)}`, {
        ...encodeSettings(applyAll<Settings>({}, changes)),
        ...(typeof shape === "number"
          ? { dimension: shape, metric: rest[0] ?? "cosine" }
          : {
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
      const { enabled, node_id: nodeId, nodes = [] } = await send("GET", "/v1/cluster");
      return withoutUndefined({ enabled, nodeId, nodes });
    },
    flushAll: async () => (await send("POST", "/v1/admin/drain")).collections_flushed,
    collection,
  });
};
