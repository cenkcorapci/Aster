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
  /** Seals recent writes and waits for their index. */
  readonly flush: () => Promise<void>;
  /** Deletes the collection and its data. */
  readonly drop: () => Promise<void>;
}

export interface Aster {
  /** Resolves when the server answers. */
  readonly health: () => Promise<void>;
  /** Creates a collection, or returns the existing one of that name. */
  readonly createCollection: (
    name: string,
    dimension: number,
    metric?: Metric,
  ) => Promise<Collection>;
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

/** Higher finds more of the true neighbours and takes longer. */
export const efSearch =
  (ef: number): Change<Search> =>
  (search) => ({ ...search, efSearch: ef });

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
    createCollection: async (name: string, dimension: number, metric: Metric = "cosine") => {
      await send("PUT", `/v1/collections/${encodeURIComponent(name)}`, { dimension, metric });
      return collection(name);
    },
    collection,
  });
};
