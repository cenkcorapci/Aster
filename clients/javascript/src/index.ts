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

export type Metric = "cosine" | "l2" | "dot";

/** A pure function from a value to a changed copy. */
export type Change<T> = (value: T) => T;

export interface Document {
  readonly id: string;
  readonly vector: readonly number[];
  readonly tags: readonly string[];
  readonly metadata: string;
  /** Microseconds; the newest write wins. Undefined means now. */
  readonly timestamp?: number;
}

export interface Search {
  readonly vector: readonly number[];
  readonly topK?: number;
  readonly efSearch?: number;
  readonly tags: readonly string[];
}

/** Settings of a collection. Limits default to 0, which means unlimited. */
export interface Settings {
  /** Links per node of the search graph. Fixed once the collection exists. Default 16. */
  readonly hnswM?: number;
  /** Effort of building the graph. Fixed once the collection exists. Default 128. */
  readonly hnswEfConstruction?: number;
  /** `efSearch` of searches that give none. Default 64. */
  readonly efSearch?: number;
  readonly maxVectors?: number;
  /** Memory for writes that are not on disk yet. */
  readonly memoryBudgetBytes?: number;
  /** Searches per second. */
  readonly maxQps?: number;
  /** Size of the vectors: count x dimension x 4 bytes. */
  readonly storageQuotaBytes?: number;
}

/**
 * The configuration of a collection. Aster Cloud and servers before 1.6.0 leave
 * settings out.
 */
export interface CollectionInfo extends Settings {
  readonly name: string;
  readonly dimension: number;
  readonly metric: Metric;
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
}

export interface Config {
  readonly apiKey?: string;
  /** Per request. Default 30,000. */
  readonly timeoutMs?: number;
}

/** A handle to one collection. Its functions can be passed around freely. */
export interface Collection {
  readonly name: string;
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
  /** The nearest documents, best first. */
  readonly search: (vector: Vector, ...options: Change<Search>[]) => Promise<readonly Hit[]>;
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
   */
  readonly createCollection: (
    name: string,
    dimension: number,
    metric?: Metric,
    ...settings: Change<Settings>[]
  ) => Promise<Collection>;
  readonly listCollections: () => Promise<readonly CollectionInfo[]>;
  readonly usage: () => Promise<Usage>;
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

/** Builds a document: `document("sku-1", vector, tagged("sale"), metadata("Lamp"))`. */
export const document = (
  id: string,
  vector: Vector,
  ...options: Change<Document>[]
): Document => applyAll<Document>({ id, vector: Array.from(vector), tags: [], metadata: "" }, options);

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

/** How many documents to return. Default 10. */
export const topK =
  (count: number): Change<Search> =>
  (search) => ({ ...search, topK: count });

/**
 * Higher finds more of the true neighbours and takes longer. On a collection, for
 * the searches that give none.
 */
export const efSearch =
  (ef: number) =>
  <T extends { readonly efSearch?: number }>(value: T): T => ({ ...value, efSearch: ef });

const setting =
  (key: keyof Settings) =>
  (value: number): Change<Settings> =>
  (settings) => ({ ...settings, [key]: value });

/** Links per node of the search graph, for `createCollection`. Default 16. */
export const hnswM = setting("hnswM");
/** Effort of building the search graph, for `createCollection`. Default 128. */
export const hnswEfConstruction = setting("hnswEfConstruction");
/** Most documents a collection may hold; 0 is unlimited. */
export const maxVectors = setting("maxVectors");
/** Most memory for writes that are not on disk yet; 0 is unlimited. */
export const memoryBudgetBytes = setting("memoryBudgetBytes");
/** Most searches per second; 0 is unlimited. */
export const maxQps = setting("maxQps");
/** Largest size of the vectors, count x dimension x 4 bytes; 0 is unlimited. */
export const storageQuotaBytes = setting("storageQuotaBytes");

const encodeSettings = (changes: readonly Change<Settings>[]) => {
  const settings = applyAll<Settings>({}, changes);
  return {
    hnsw_m: settings.hnswM,
    hnsw_ef_construction: settings.hnswEfConstruction,
    hnsw_ef_search: settings.efSearch,
    max_vectors: settings.maxVectors,
    memory_budget_bytes: settings.memoryBudgetBytes,
    max_qps: settings.maxQps,
    storage_quota_bytes: settings.storageQuotaBytes,
  };
};

const decodeInfo = (json: any): CollectionInfo => ({
  name: json.name,
  dimension: json.dimension,
  metric: json.metric,
  hnswM: json.hnsw_m,
  hnswEfConstruction: json.hnsw_ef_construction,
  efSearch: json.hnsw_ef_search,
  maxVectors: json.max_vectors,
  memoryBudgetBytes: json.memory_budget_bytes,
  maxQps: json.max_qps,
  storageQuotaBytes: json.storage_quota_bytes,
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
const encode = ({ id, vector, tags, timestamp, metadata }: Document) => ({
  id,
  vector,
  tags,
  timestamp,
  metadata,
});

const collectionOf = (send: Send, name: string): Collection => {
  const path = `/v1/collections/${encodeURIComponent(name)}`;
  const doc = (id: string) => `${path}/docs/${encodeURIComponent(id)}`;
  return Object.freeze({
    name,
    upsert: async (document: Document) => {
      await send("PUT", doc(document.id), encode(document));
    },
    upsertAll: async (documents: Iterable<Document>) => {
      await send("POST", `${path}/docs`, { docs: Array.from(documents, encode) });
    },
    get: (id: string) => send("GET", doc(id)).catch(missingAsUndefined),
    remove: async (id: string) => {
      await send("DELETE", doc(id));
    },
    search: async (vector: Vector, ...options: Change<Search>[]) => {
      const search = applyAll<Search>({ vector: Array.from(vector), tags: [] }, options);
      const { hits } = await send("POST", `${path}/search`, {
        vector: search.vector,
        top_k: search.topK ?? 10,
        ef_search: search.efSearch,
        tags: search.tags.length ? search.tags : undefined,
      });
      return hits;
    },
    info: async () => decodeInfo(await send("GET", path)),
    configure: async (...changes: Change<Settings>[]) =>
      decodeInfo(await send("PATCH", path, encodeSettings(changes))),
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
      dimension: number,
      metric: Metric = "cosine",
      ...settings: Change<Settings>[]
    ) => {
      await send("PUT", `/v1/collections/${encodeURIComponent(name)}`, {
        dimension,
        metric,
        ...encodeSettings(settings),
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
    flushAll: async () => (await send("POST", "/v1/admin/drain")).collections_flushed,
    collection,
  });
};
