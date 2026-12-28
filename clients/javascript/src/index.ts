/**
 * Client for the Aster vector database. Talks to `aster serve` over its HTTP
 * JSON API with the built-in `fetch`; no dependencies.
 *
 * ```ts
 * const client = new AsterClient({ url: "http://127.0.0.1:8080" });
 * const products = await client.createCollection("products", { dimension: 384 });
 * await products.upsert({ id: "doc-1", vector, tags: ["electronics"] });
 * const hits = await products.search(query, { topK: 10 });
 * ```
 */

export interface ClientOptions {
  /** Server address, e.g. "http://127.0.0.1:8080". */
  url: string;
  apiKey?: string;
  /** Per request. Default 30,000. */
  timeoutMs?: number;
}

/** Vectors are accepted as Float32Array or number[]. */
export type Vector = Float32Array | number[];

export interface DocumentInput {
  id: string;
  vector: Vector;
  tags?: string[];
  /** Microseconds; the newest write wins. Default: now. */
  timestamp?: number;
  metadata?: string;
}

export interface Document {
  id: string;
  vector: number[];
  tags: string[];
  timestamp: number;
  metadata: string;
}

export interface Hit {
  id: string;
  /** Higher is better for every metric. */
  score: number;
}

export interface CollectionOptions {
  dimension: number;
  metric?: "cosine" | "l2" | "dot";
}

export interface SearchOptions {
  topK?: number;
  /** Per-query recall/latency knob; omitted = collection default. */
  efSearch?: number;
  /** Only documents carrying these tags. */
  tags?: string[];
}

/** An error response from the server. */
export class AsterError extends Error {
  constructor(readonly status: number, message: string) {
    super(message);
    this.name = "AsterError";
  }
}

type Send = (method: string, path: string, body?: unknown) => Promise<any>;

// Metadata goes last; undefined fields are dropped by JSON.stringify.
const encode = (d: DocumentInput) => ({
  id: d.id,
  vector: Array.from(d.vector),
  tags: d.tags,
  timestamp: d.timestamp,
  metadata: d.metadata,
});

export class Collection {
  private readonly path: string;

  /** Use AsterClient.collection() or createCollection(). */
  constructor(readonly name: string, private readonly send: Send) {
    this.path = `/v1/collections/${encodeURIComponent(name)}`;
  }

  private doc(id: string): string {
    return `${this.path}/docs/${encodeURIComponent(id)}`;
  }

  /** Inserts or replaces one document. */
  async upsert(doc: DocumentInput): Promise<void> {
    await this.send("PUT", this.doc(doc.id), encode(doc));
  }

  /**
   * Writes many documents in one request (server 1.2.0 or newer). Limited to
   * 16 MiB and 10,000 documents with distinct ids.
   */
  async upsertBatch(docs: DocumentInput[]): Promise<void> {
    await this.send("POST", `${this.path}/docs`, { docs: docs.map(encode) });
  }

  /** The document, or null if there is none. */
  async get(id: string): Promise<Document | null> {
    try {
      return await this.send("GET", this.doc(id));
    } catch (e) {
      if (e instanceof AsterError && e.status === 404) return null;
      throw e;
    }
  }

  async delete(id: string): Promise<void> {
    await this.send("DELETE", this.doc(id));
  }

  /** The nearest documents, best first. */
  async search(vector: Vector, options: SearchOptions = {}): Promise<Hit[]> {
    const body = {
      vector: Array.from(vector),
      top_k: options.topK,
      ef_search: options.efSearch,
      tags: options.tags,
    };
    return (await this.send("POST", `${this.path}/search`, body)).hits;
  }

  /** Seals recent writes and waits for their index. */
  async flush(): Promise<void> {
    await this.send("POST", `${this.path}/flush`);
  }

  /** Deletes the collection and its data. */
  async drop(): Promise<void> {
    await this.send("DELETE", this.path);
  }
}

export class AsterClient {
  private readonly base: string;

  constructor(private readonly options: ClientOptions) {
    this.base = options.url.replace(/\/+$/, "");
  }

  private readonly send: Send = async (method, path, body) => {
    const headers: Record<string, string> = {};
    if (body !== undefined) headers["Content-Type"] = "application/json";
    if (this.options.apiKey) headers["X-API-Key"] = this.options.apiKey;
    const response = await fetch(this.base + path, {
      method,
      headers,
      body: body === undefined ? undefined : JSON.stringify(body),
      signal: AbortSignal.timeout(this.options.timeoutMs ?? 30_000),
    });
    const text = await response.text();
    if (response.ok) return JSON.parse(text);
    let message = text;
    try {
      message = JSON.parse(text).error ?? text;
    } catch {
      // Not from Aster, e.g. a proxy's error page.
    }
    throw new AsterError(response.status, message);
  };

  /** Resolves when the server answers. */
  async health(): Promise<void> {
    await this.send("GET", "/health");
  }

  /** Creates a collection, or returns the existing one of that name. */
  async createCollection(name: string, options: CollectionOptions): Promise<Collection> {
    const collection = this.collection(name);
    await this.send("PUT", `/v1/collections/${encodeURIComponent(name)}`, {
      dimension: options.dimension,
      metric: options.metric ?? "cosine",
    });
    return collection;
  }

  /** A handle; performs no I/O. */
  collection(name: string): Collection {
    return new Collection(name, this.send);
  }
}
