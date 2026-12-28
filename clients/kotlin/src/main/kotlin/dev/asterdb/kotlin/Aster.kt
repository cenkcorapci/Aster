package dev.asterdb.kotlin

import dev.asterdb.AsterClient
import dev.asterdb.SettingsBuilder
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CompletionException
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException
import kotlin.coroutines.suspendCoroutine
import kotlin.time.Duration
import kotlin.time.Duration.Companion.seconds
import kotlin.time.toJavaDuration

/** A stored vector; see [document]. */
public typealias Document = dev.asterdb.Document

/** A search result. A higher score is better for every metric. */
public typealias Hit = dev.asterdb.Hit

/** How vectors are compared. */
public typealias Metric = dev.asterdb.Metric

/** A request that failed. `status()` is the HTTP status, or 0 when no answer arrived. */
public typealias AsterException = dev.asterdb.AsterException

/** The configuration of a collection. */
public typealias CollectionInfo = dev.asterdb.CollectionInfo

/** Live numbers of a collection. */
public typealias CollectionStats = dev.asterdb.CollectionStats

/** Totals of a server. */
public typealias Usage = dev.asterdb.Usage

@DslMarker
@Target(AnnotationTarget.CLASS)
public annotation class AsterDsl

/** Options of [Aster]. */
@AsterDsl
public class AsterConfig internal constructor() {
    /** Sent with every request. */
    public var apiKey: String? = null

    /** Per request. */
    public var timeout: Duration = 30.seconds
}

/**
 * Connects to `aster serve`. Performs no I/O.
 *
 * ```
 * val aster = Aster("http://127.0.0.1:8080") { apiKey = "secret" }
 * val products = aster.createCollection("products", dimension = 3)
 *
 * products.upsert("sku-1", floatArrayOf(0.1f, 0.2f, 0.3f)) { tag("sale") }
 * val hits = products.search(floatArrayOf(0.1f, 0.2f, 0.3f)) { topK = 5; tag("sale") }
 * ```
 */
public fun Aster(url: String, configure: AsterConfig.() -> Unit = {}): Aster {
    val config = AsterConfig().apply(configure)
    return Aster(
        AsterClient.builder()
            .url(url)
            .apiKey(config.apiKey)
            .timeout(config.timeout.toJavaDuration())
            .build()
    )
}

/**
 * Client for the Aster vector database. Thread-safe; connections are reused.
 *
 * Suspend functions never block a thread and work in any coroutine. They throw [AsterException].
 * Cancelling a coroutine does not abort a request that was already sent; the timeout bounds it.
 */
public class Aster internal constructor(private val client: AsterClient) {
    /** Returns when the server answers. */
    public suspend fun health() {
        client.healthAsync().await()
    }

    /** Creates the collection, or returns the existing one of that name unchanged. */
    public suspend fun createCollection(
        name: String,
        dimension: Int,
        metric: Metric = Metric.COSINE,
    ): AsterCollection = createCollection(name, dimension, metric) {}

    /**
     * Creates the collection with settings, or returns the existing one of that name unchanged:
     * `createCollection("products", dimension = 384) { hnswM = 32; maxVectors = 1_000_000 }`.
     */
    public suspend fun createCollection(
        name: String,
        dimension: Int,
        metric: Metric = Metric.COSINE,
        settings: CollectionSettings.() -> Unit,
    ): AsterCollection {
        val chosen = CollectionSettings().apply(settings)
        val builder = client.newCollection(name).dimension(dimension).metric(metric)
        chosen.hnswM?.let(builder::hnswM)
        chosen.hnswEfConstruction?.let(builder::hnswEfConstruction)
        chosen.applyTo(builder)
        return AsterCollection(builder.createAsync().await())
    }

    /** Describes every collection. */
    public suspend fun listCollections(): List<CollectionInfo> =
        client.listCollectionsAsync().await()

    /** Totals of the server. */
    public suspend fun usage(): Usage = client.usageAsync().await()

    /** Flushes every collection, for example before a shutdown. Returns how many. */
    public suspend fun flushAll(): Long = client.flushAllAsync().await()

    /** A handle to an existing collection; performs no I/O. */
    public fun collection(name: String): AsterCollection = AsterCollection(client.collection(name))
}

/** Handle to one collection. Immutable and thread-safe. */
public class AsterCollection
internal constructor(private val collection: dev.asterdb.Collection) {
    /** Inserts or replaces one document. */
    public suspend fun upsert(document: Document) {
        collection.upsertAsync(document).await()
    }

    /** Inserts or replaces one document: `upsert("sku-1", vector) { tag("sale") }`. */
    public suspend fun upsert(
        id: String,
        vector: FloatArray,
        build: DocumentBuilder.() -> Unit = {},
    ) {
        upsert(document(id, vector, build))
    }

    /**
     * Writes many documents in one request, as a whole or not at all (server 1.2.0 or newer).
     * Limited to 16 MiB and 10,000 documents with distinct ids.
     */
    public suspend fun upsertAll(documents: Iterable<Document>) {
        collection.upsertBatchAsync(documents.toList()).await()
    }

    /** The document, or null if there is none. */
    public suspend fun get(id: String): Document? = collection.getAsync(id).await().orElse(null)

    /** Removes a document. */
    public suspend fun delete(id: String) {
        collection.deleteAsync(id).await()
    }

    /** The nearest documents, best first: `search(vector) { topK = 5; tag("sale") }`. */
    public suspend fun search(vector: FloatArray, build: SearchBuilder.() -> Unit = {}): List<Hit> {
        val search = SearchBuilder().apply(build)
        val query = collection.query(*vector).topK(search.topK).tags(search.tags)
        search.efSearch?.let(query::efSearch)
        return query.runAsync().await()
    }

    /** The configuration. */
    public suspend fun info(): CollectionInfo = collection.infoAsync().await()

    /**
     * Changes settings of the running collection and returns the new configuration (server 1.6.0 or
     * newer): `configure { maxVectors = 2_000_000; hnswEfSearch = 128 }`.
     */
    public suspend fun configure(change: ChangeableSettings.() -> Unit): CollectionInfo {
        val changes = ChangeableSettings().apply(change)
        return collection.configure().also(changes::applyTo).applyAsync().await()
    }

    /** Live numbers. */
    public suspend fun stats(): CollectionStats = collection.statsAsync().await()

    /**
     * Merges all segments and reclaims the space of deleted documents. Flush first to include
     * recent ones. Raise the `timeout` for large collections; after a timeout the server still
     * finishes the work.
     */
    public suspend fun compact() {
        collection.compactAsync().await()
    }

    /** Seals recent writes and waits for their index. */
    public suspend fun flush() {
        collection.flushAsync().await()
    }

    /** Deletes the collection and its data. */
    public suspend fun drop() {
        collection.dropAsync().await()
    }
}

/**
 * Settings that can change while a collection is in use. Null keeps the default or the current
 * value. Limits default to 0, which means unlimited; requests over a limit fail with status 429.
 */
@AsterDsl
public open class ChangeableSettings internal constructor() {
    /** `efSearch` of searches that give none. Default 64. */
    public var hnswEfSearch: Int? = null

    /** Most documents the collection may hold. */
    public var maxVectors: Long? = null

    /** Most memory for writes that are not on disk yet. */
    public var memoryBudgetBytes: Long? = null

    /** Most searches per second. */
    public var maxQps: Long? = null

    /** Largest size of the vectors: count x dimension x 4 bytes. */
    public var storageQuotaBytes: Long? = null

    internal fun applyTo(builder: SettingsBuilder<*>) {
        hnswEfSearch?.let(builder::hnswEfSearch)
        maxVectors?.let(builder::maxVectors)
        memoryBudgetBytes?.let(builder::memoryBudgetBytes)
        maxQps?.let(builder::maxQps)
        storageQuotaBytes?.let(builder::storageQuotaBytes)
    }
}

/** All settings, for a new collection. */
@AsterDsl
public class CollectionSettings internal constructor() : ChangeableSettings() {
    /** Links per node of the search graph. Default 16. Fixed once the collection exists. */
    public var hnswM: Int? = null

    /** Effort of building the search graph. Default 128. Fixed once the collection exists. */
    public var hnswEfConstruction: Int? = null
}

/** A document: `document("sku-1", vector) { tag("sale"); metadata = "Lamp" }`. */
public fun document(
    id: String,
    vector: FloatArray,
    build: DocumentBuilder.() -> Unit = {},
): Document {
    val builder = DocumentBuilder().apply(build)
    return Document(id, vector, builder.tags, builder.metadata, builder.timestamp)
}

/** The optional parts of a [document]. */
@AsterDsl
public class DocumentBuilder internal constructor() {
    internal val tags = mutableListOf<String>()

    /** Free text stored with the vector. */
    public var metadata: String = ""

    /** Microseconds; the newest write of a document wins. Null means now. */
    public var timestamp: Long? = null

    /** Adds tags. */
    public fun tag(vararg tags: String) {
        this.tags += tags
    }
}

/** The options of a search. */
@AsterDsl
public class SearchBuilder internal constructor() {
    internal val tags = mutableListOf<String>()

    /** How many documents to return. */
    public var topK: Int = 10

    /** Higher finds more of the true neighbours and takes longer. Null: the collection's default. */
    public var efSearch: Int? = null

    /** Only documents with all of these tags. */
    public fun tag(vararg tags: String) {
        this.tags += tags
    }
}

private suspend fun <T> CompletableFuture<T>.await(): T = suspendCoroutine { continuation ->
    whenComplete { value, error ->
        if (error == null) {
            continuation.resume(value)
        } else {
            val cause = if (error is CompletionException) error.cause ?: error else error
            continuation.resumeWithException(cause)
        }
    }
}
