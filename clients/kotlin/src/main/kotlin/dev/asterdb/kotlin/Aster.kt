package dev.asterdb.kotlin

import dev.asterdb.AsterClient
import dev.asterdb.CollectionBuilder
import dev.asterdb.ColumnBuilder
import dev.asterdb.Filter
import dev.asterdb.Query
import dev.asterdb.SettingsBuilder
import dev.asterdb.VectorBuilder
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CompletionException
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException
import kotlin.coroutines.suspendCoroutine
import kotlin.time.Duration
import kotlin.time.Duration.Companion.seconds
import kotlin.time.toJavaDuration

/** A stored vector, or several named ones, and values in columns; see [document]. */
public typealias Document = dev.asterdb.Document

/** A search result. A higher score is better for every metric. */
public typealias Hit = dev.asterdb.Hit

/** How vectors are compared. */
public typealias Metric = dev.asterdb.Metric

/** How vectors are searched. */
public typealias Index = dev.asterdb.Index

/** How vectors are stored. */
public typealias Encoding = dev.asterdb.Encoding

/** How many replicas in a cluster a request waits for (server 1.8.0 or newer). */
public typealias Consistency = dev.asterdb.Consistency

/** The state of a cluster. */
public typealias Cluster = dev.asterdb.Cluster

/** How a search over several named vectors combines their scores. */
public typealias Fusion = dev.asterdb.Fusion

/** A request that failed. `status()` is the HTTP status, or 0 when no answer arrived. */
public typealias AsterException = dev.asterdb.AsterException

/** The configuration of a collection. */
public typealias CollectionInfo = dev.asterdb.CollectionInfo

/** The configuration of a named vector. */
public typealias VectorInfo = dev.asterdb.VectorInfo

/** Live numbers of a collection. */
public typealias CollectionStats = dev.asterdb.CollectionStats

/** Totals of a server. */
public typealias Usage = dev.asterdb.Usage

/** What a column holds (server 1.9.0 or newer). */
public typealias ColumnType = dev.asterdb.ColumnType

/** What a word is, in a column with full-text search. */
public typealias Tokenizer = dev.asterdb.Tokenizer

/** Which forms of a word are the same, in a column with full-text search. */
public typealias Stemmer = dev.asterdb.Stemmer

/** The configuration of a column. */
public typealias ColumnInfo = dev.asterdb.ColumnInfo

/**
 * Values by name: `hit.columns.getDouble("price")`. Those with a type are better than
 * `hit.columns["price"]`, as the server writes the float 20.0 as `20` and exact decimals as text.
 */
public typealias Values = dev.asterdb.Values

/** The few values of a very wide vector that are not 0; see [sparseVector]. */
public typealias SparseVector = dev.asterdb.SparseVector

/** Documents with the same value of the column in [SearchBuilder.groupBy]. */
public typealias Group = dev.asterdb.Group

/** A number to work out for every group; see [SearchBuilder.aggregate]. */
public typealias Aggregate = dev.asterdb.Aggregate

/** A search that is running; from [Aster.queries]. */
public typealias RunningQuery = dev.asterdb.RunningQuery

/** A value for a sparse column: `sparseVector(17 to 0.8, 4211 to 0.3)`, weights by index. */
public fun sparseVector(vararg weights: Pair<Number, Number>): SparseVector =
    SparseVector.of(
        LongArray(weights.size) { weights[it].first.toLong() },
        FloatArray(weights.size) { weights[it].second.toFloat() },
    )

/**
 * The hits of a search, best first, and with [SearchBuilder.groupBy] or [SearchBuilder.aggregate]
 * their [groups].
 */
public class Hits
internal constructor(private val hits: List<Hit>, public val groups: List<Group>) :
    List<Hit> by hits {
    override fun equals(other: Any?): Boolean = hits == other

    override fun hashCode(): Int = hits.hashCode()

    override fun toString(): String = hits.toString()
}

/** Infinite is what the server calls 0. */
private fun Duration.toJava(): java.time.Duration =
    if (this == Duration.INFINITE) java.time.Duration.ZERO else toJavaDuration()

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

    /**
     * Who is asking, such as the name of your service, to recognise its searches: see
     * [Aster.queries]. ASCII only.
     */
    public var name: String? = null

    /**
     * Other addresses of the same server or cluster. The URL given to [Aster] is used first, and
     * these are tried in order if a connection fails.
     */
    public var urls: List<String> = emptyList()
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
    val builder = AsterClient.builder()
    if (config.urls.isEmpty()) builder.url(url) else builder.urls(*(listOf(url) + config.urls).toTypedArray())
    return Aster(
        builder
            .apiKey(config.apiKey)
            .timeout(config.timeout.toJavaDuration())
            .name(config.name)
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
    ): AsterCollection =
        create(client.newCollection(name).dimension(dimension).metric(metric), settings)

    /**
     * Creates a collection whose documents have named vectors, or returns the existing one of that
     * name unchanged (server 1.7.0 or newer):
     * ```
     * aster.createCollection("shop") {
     *     vector("title", dimension = 384)
     *     vector("image", dimension = 512, metric = Metric.L2) { index = Index.IVF }
     *     column("price", ColumnType.FLOAT)
     * }
     * ```
     * With columns, vectors are optional (server 1.9.0 or newer).
     */
    public suspend fun createCollection(
        name: String,
        settings: CollectionSettings.() -> Unit,
    ): AsterCollection = create(client.newCollection(name), settings)

    private suspend fun create(
        builder: CollectionBuilder,
        settings: CollectionSettings.() -> Unit,
    ): AsterCollection {
        CollectionSettings().apply(settings).applyTo(builder)
        return AsterCollection(builder.createAsync().await())
    }

    /** Describes every collection. */
    public suspend fun listCollections(): List<CollectionInfo> =
        client.listCollectionsAsync().await()

    /** Totals of the server. */
    public suspend fun usage(): Usage = client.usageAsync().await()

    /** The nodes of the cluster and their state (server 1.8.0 or newer). */
    public suspend fun cluster(): Cluster = client.clusterAsync().await()

    /** Starts removing a node. Force skips draining the node first. */
    public suspend fun removeNode(id: String, force: Boolean = false) {
        client.removeNodeAsync(id, force).await()
    }

    /**
     * The searches that are running, the longest first (server 1.9.0 or newer). With [client] only
     * those of clients with that [AsterConfig.name].
     */
    public suspend fun queries(client: String? = null): List<RunningQuery> =
        (if (client == null) this.client.queriesAsync() else this.client.queriesAsync(client))
            .await()

    /**
     * Stops one of the [queries]. Whoever waits for it gets an [AsterException] with status 499.
     * Fails with status 404 if it is not running any more.
     */
    public suspend fun stopQuery(id: String) {
        client.stopQueryAsync(id).await()
    }

    /** Stops all searches of the clients with this [AsterConfig.name]. Returns how many. */
    public suspend fun stopQueries(client: String): Long =
        this.client.stopQueriesAsync(client).await()

    /** Flushes every collection, for example before a shutdown. Returns how many. */
    public suspend fun flushAll(): Long = client.flushAllAsync().await()

    /** Raw Prometheus text from `/metrics`. */
    public suspend fun metrics(): String = client.metricsAsync().await()

    /** A handle to an existing collection; performs no I/O. */
    public fun collection(name: String): AsterCollection = AsterCollection(client.collection(name))
}

/** Handle to one collection. Immutable and thread-safe. */
public class AsterCollection
internal constructor(private val collection: dev.asterdb.Collection) {
    /**
     * The same collection, whose reads, writes and searches wait for this many replicas, whatever
     * it is set to (server 1.8.0 or newer):
     * `products.withConsistency(Consistency.ALL).get("sku-1")`.
     */
    public fun withConsistency(level: Consistency): AsterCollection =
        AsterCollection(collection.withConsistency(level))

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
     * Inserts or replaces one document with named vectors (server 1.7.0 or newer):
     * `upsert("sku-1", mapOf("title" to title, "image" to image)) { tag("sale") }`.
     */
    public suspend fun upsert(
        id: String,
        vectors: Map<String, FloatArray>,
        build: DocumentBuilder.() -> Unit = {},
    ) {
        upsert(document(id, vectors, build))
    }

    /**
     * Inserts or replaces one document without a vector, in a collection that has columns (server
     * 1.9.0 or newer): `upsert("sku-1") { columns("title" to "Lamp") }`.
     */
    public suspend fun upsert(id: String, build: DocumentBuilder.() -> Unit) {
        upsert(document(id, build))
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
    public suspend fun search(vector: FloatArray, build: SearchBuilder.() -> Unit = {}): Hits =
        run(collection.query(*vector), build)

    /**
     * The documents nearest to all of these named vectors, best first (server 1.7.0 or newer):
     * `search(mapOf("title" to title, "image" to image)) { weight("title", 2.0) }`.
     */
    public suspend fun search(
        vectors: Map<String, FloatArray>,
        build: SearchBuilder.() -> Unit = {},
    ): Hits = run(collection.query(vectors), build)

    /**
     * Searches columns only (server 1.9.0 or newer): `search { match("title", "desk lamp") }`. The
     * others take [SearchBuilder.match] too, beside their vectors.
     */
    public suspend fun search(build: SearchBuilder.() -> Unit): Hits =
        run(collection.query(emptyMap()), build)

    /**
     * The documents nearest to a stored one, without itself (server 1.7.0 or newer):
     * `searchLike("sku-1") { topK = 5 }`. Fails with status 404 if there is no such document.
     */
    public suspend fun searchLike(id: String, build: SearchBuilder.() -> Unit = {}): Hits =
        run(collection.like(id), build)

    private suspend fun run(query: Query, build: SearchBuilder.() -> Unit): Hits {
        val options = SearchBuilder().apply(build)
        options.applyTo(query)
        if (!options.grouped) return Hits(query.runAsync().await(), emptyList())
        val groups = query.runGroupsAsync().await()
        return Hits(groups.flatMap { it.hits }, groups)
    }

    /** The configuration. */
    public suspend fun info(): CollectionInfo = collection.infoAsync().await()

    /**
     * Changes settings of the running collection and returns the new configuration (server 1.6.0 or
     * newer): `configure { maxVectors = 2_000_000; hnswEfSearch = 128 }`. Everything else, such as
     * columns and the index type, is fixed when a collection is created.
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

    /**
     * `probes` of searches that give none, for an [Index.IVF] index (server 1.7.0 or newer).
     * Default: a tenth of the lists, at least 8.
     */
    public var ivfProbes: Int? = null

    /** Most documents the collection may hold. */
    public var maxVectors: Long? = null

    /** Most memory for writes that are not on disk yet. */
    public var memoryBudgetBytes: Long? = null

    /** Most searches per second. */
    public var maxQps: Long? = null

    /** Largest size of the vectors: count x dimension x 4 bytes. */
    public var storageQuotaBytes: Long? = null

    /**
     * Documents written from now on vanish after this time, rounded up to seconds, unless they have
     * their own [DocumentBuilder.ttl] (server 1.9.0 or newer). Zero or infinite: never, the default.
     */
    public var ttl: Duration? = null

    /** Parts of a collection. Changing this on a running collection starts a resize. */
    public var virtualNodes: Int? = null

    /** How many nodes of a cluster have a copy. */
    public var replicationFactor: Int? = null

    /** Copy counts by data center. An empty map clears the policy. */
    public var datacenters: Map<String, Int>? = null

    /** How many copies in a cluster a write waits for. Default [Consistency.QUORUM]. */
    public var writeConsistency: Consistency? = null

    /** How many copies in a cluster a read or search asks. Default [Consistency.QUORUM]. */
    public var readConsistency: Consistency? = null

    internal fun applyTo(builder: SettingsBuilder<*>) {
        writeConsistency?.let(builder::writeConsistency)
        readConsistency?.let(builder::readConsistency)
        replicationFactor?.let(builder::replicationFactor)
        datacenters?.let(builder::datacenters)
        virtualNodes?.let(builder::virtualNodes)
        hnswEfSearch?.let(builder::hnswEfSearch)
        ivfProbes?.let(builder::ivfProbes)
        maxVectors?.let(builder::maxVectors)
        memoryBudgetBytes?.let(builder::memoryBudgetBytes)
        maxQps?.let(builder::maxQps)
        storageQuotaBytes?.let(builder::storageQuotaBytes)
        ttl?.let { builder.ttl(it.toJava()) }
    }
}

/** All settings, for a new collection. */
@AsterDsl
public class CollectionSettings internal constructor() : ChangeableSettings() {
    /** Links per node of the search graph. Default 16. Fixed once the collection exists. */
    public var hnswM: Int? = null

    /** Effort of building the search graph. Default 128. Fixed once the collection exists. */
    public var hnswEfConstruction: Int? = null

    /** Default [Index.HNSW]. Named vectors have their own. Server 1.7.0 or newer. */
    public var index: Index? = null

    /** Default [Encoding.FLOAT32]. Named vectors have their own. Server 1.7.0 or newer. */
    public var encoding: Encoding? = null

    /**
     * Groups per segment of an [Index.IVF] index. Default: the square root of the number of
     * vectors. Fixed once the collection exists.
     */
    public var ivfLists: Int? = null

    private val vectors = mutableListOf<(CollectionBuilder) -> Unit>()
    private val columns = mutableListOf<(CollectionBuilder) -> Unit>()

    /**
     * Adds a column that documents can have a value in (server 1.9.0 or newer). Strings and texts
     * can have full-text search: `column("title", ColumnType.STRING) { stemmer = Stemmer.ENGLISH }`.
     * Fixed once the collection exists.
     */
    public fun column(
        name: String,
        type: ColumnType,
        settings: (ColumnSettings.() -> Unit)? = null,
    ) {
        val chosen = settings?.let { ColumnSettings().apply(it) }
        columns += { it.column(name, type) { c -> chosen?.applyTo(c) } }
    }

    /** Adds a named vector that documents can have, instead of a single one. */
    public fun vector(
        name: String,
        dimension: Int,
        metric: Metric = Metric.COSINE,
        settings: VectorSettings.() -> Unit = {},
    ) {
        val chosen = VectorSettings().apply(settings)
        vectors += { it.vector(name, dimension) { v -> chosen.applyTo(v.metric(metric)) } }
    }

    internal fun applyTo(builder: CollectionBuilder) {
        super.applyTo(builder)
        hnswM?.let(builder::hnswM)
        hnswEfConstruction?.let(builder::hnswEfConstruction)
        index?.let(builder::index)
        encoding?.let(builder::encoding)
        ivfLists?.let(builder::ivfLists)
        vectors.forEach { it(builder) }
        columns.forEach { it(builder) }
    }
}

/**
 * How words are found in a [ColumnType.STRING] or [ColumnType.TEXT] column. Null keeps the default.
 * Any setting turns [search] on.
 */
@AsterDsl
public class ColumnSettings internal constructor() {
    /** Indexes the words, for [SearchBuilder.match]. */
    public var search: Boolean = false

    /** Default [Tokenizer.WORD]. */
    public var tokenizer: Tokenizer? = null

    /** Default [Stemmer.NONE]. */
    public var stemmer: Stemmer? = null

    /** Ignores the usual English words, such as *the* and *of*. */
    public var englishStopwords: Boolean = false

    private val stopwords = mutableListOf<String>()

    /** Whether *Lamp* is *lamp*. Default true. */
    public var lowercase: Boolean? = null

    /** Whether *café* is *cafe*. Default true. */
    public var foldAccents: Boolean? = null

    /** Whether I and İ are the capitals of ı and i. Default false. */
    public var turkish: Boolean? = null

    /** Shorter words are ignored. Default 1. */
    public var minLength: Int? = null

    /** Longer words are ignored. Default 40. */
    public var maxLength: Int? = null

    /** How much of a word [Tokenizer.PREFIX] needs. Default 2. */
    public var minPrefix: Int? = null

    /** How much of a word [Tokenizer.PREFIX] indexes. Default 12. */
    public var maxPrefix: Int? = null

    /** How much repeated words count. Default 1.2. */
    public var k1: Double? = null

    /** How much long texts are held back. Default 0.75. */
    public var b: Double? = null

    /** Ignores these words too. */
    public fun stopwords(vararg words: String) {
        stopwords += words
    }

    internal fun applyTo(builder: ColumnBuilder) {
        if (search) builder.search()
        tokenizer?.let(builder::tokenizer)
        stemmer?.let(builder::stemmer)
        if (englishStopwords) builder.englishStopwords()
        if (stopwords.isNotEmpty()) builder.stopwords(*stopwords.toTypedArray())
        lowercase?.let(builder::lowercase)
        foldAccents?.let(builder::foldAccents)
        turkish?.let(builder::turkish)
        minLength?.let(builder::minLength)
        maxLength?.let(builder::maxLength)
        minPrefix?.let(builder::minPrefix)
        maxPrefix?.let(builder::maxPrefix)
        k1?.let(builder::k1)
        b?.let(builder::b)
    }
}

/** Settings of a named vector. Null keeps the default, for numbers that of the collection. */
@AsterDsl
public class VectorSettings internal constructor() {
    /** Default [Index.HNSW]. */
    public var index: Index? = null

    /** Default [Encoding.FLOAT32]. */
    public var encoding: Encoding? = null

    /** Links per node of the search graph. */
    public var hnswM: Int? = null

    /** Effort of building the search graph. */
    public var hnswEfConstruction: Int? = null

    /** `efSearch` of searches that give none. */
    public var hnswEfSearch: Int? = null

    /** Groups per segment of an [Index.IVF] index. */
    public var ivfLists: Int? = null

    /** `probes` of searches that give none. */
    public var ivfProbes: Int? = null

    internal fun applyTo(builder: VectorBuilder) {
        index?.let(builder::index)
        encoding?.let(builder::encoding)
        hnswM?.let(builder::hnswM)
        hnswEfConstruction?.let(builder::hnswEfConstruction)
        hnswEfSearch?.let(builder::hnswEfSearch)
        ivfLists?.let(builder::ivfLists)
        ivfProbes?.let(builder::ivfProbes)
    }
}

/** A document: `document("sku-1", vector) { tag("sale"); metadata = "Lamp" }`. */
public fun document(
    id: String,
    vector: FloatArray,
    build: DocumentBuilder.() -> Unit = {},
): Document = document(id, vector, emptyMap(), build)

/** A document with named vectors: `document("sku-1", mapOf("title" to title, "image" to image))`. */
public fun document(
    id: String,
    vectors: Map<String, FloatArray>,
    build: DocumentBuilder.() -> Unit = {},
): Document = document(id, floatArrayOf(), vectors, build)

/** A document without a vector: `document("sku-1") { columns("title" to "Lamp") }`. */
public fun document(id: String, build: DocumentBuilder.() -> Unit): Document =
    document(id, floatArrayOf(), emptyMap(), build)

private fun document(
    id: String,
    vector: FloatArray,
    vectors: Map<String, FloatArray>,
    build: DocumentBuilder.() -> Unit,
): Document {
    val builder = DocumentBuilder().apply(build)
    return Document(
        id,
        vector,
        builder.tags,
        builder.metadata,
        builder.timestamp,
        vectors,
        Values.of(builder.columns),
        builder.ttl?.toJava(),
        null,
    )
}

/** The optional parts of a [document]. */
@AsterDsl
public class DocumentBuilder internal constructor() {
    internal val tags = mutableListOf<String>()

    /** Free text stored with the vector. */
    public var metadata: String = ""

    /** Microseconds; the newest write of a document wins. Null means now. */
    public var timestamp: Long? = null

    /**
     * The document vanishes after this time, rounded up to seconds (server 1.9.0 or newer). Zero or
     * infinite: never. Null: what the collection says.
     */
    public var ttl: Duration? = null

    internal val columns = mutableMapOf<String, Any?>()

    /** Adds tags. */
    public fun tag(vararg tags: String) {
        this.tags += tags
    }

    /**
     * Values for columns (server 1.9.0 or newer): `columns("title" to "Lamp", "price" to 49.5)`.
     * Exact decimals are a `BigDecimal`, sparse columns take a [sparseVector], and json columns
     * maps, lists, strings, numbers and booleans. Null is no value.
     */
    public fun columns(vararg values: Pair<String, Any?>) {
        columns += values
    }
}

/** The options of a search. */
@AsterDsl
public class SearchBuilder internal constructor() {
    private val tags = mutableListOf<String>()

    /** How many documents to return. */
    public var topK: Int = 10

    /** Higher finds more of the true neighbours and takes longer. Null: the collection's default. */
    public var efSearch: Int? = null

    /**
     * With [tag]: may use the [Index.HNSW] index where that is faster (server 1.10.0 or newer).
     * That is when many documents carry the tags. Like a search without tags it may then miss
     * one; the default is exact.
     */
    public var fastTags: Boolean = false

    /** Same as [efSearch] for an [Index.IVF] index: how many lists to read. */
    public var probes: Int? = null

    /** Leaves out this many of the best, to get the next page (server 1.7.0 or newer). */
    public var offset: Int? = null

    /** Only documents that score at least this much (server 1.7.0 or newer). */
    public var minScore: Double? = null

    /** How the scores of several named vectors become one. Default [Fusion.RANK]. */
    public var fusion: Fusion? = null

    private val weights = mutableMapOf<String, Double>()
    private val fields = mutableListOf<String>()

    /** How much a named vector counts when several are searched. Default 1. */
    public fun weight(name: String, weight: Double) {
        weights[name] = weight
    }

    /** With [AsterCollection.searchLike]: the named vectors to compare. Default: all. */
    public fun fields(vararg names: String) {
        fields += names
    }

    /** Only documents with all of these tags. */
    public fun tag(vararg tags: String) {
        this.tags += tags
    }

    /** How much the vector without a name counts beside a [match]. Default 1. */
    public fun weight(weight: Double) {
        steps += { it.weight(weight) }
    }

    private val steps = mutableListOf<(Query) -> Unit>()
    internal var grouped = false
        private set

    /**
     * How many of the best [where], [sort], [groupBy] and [aggregate] choose from, up to 10,000.
     * Null: the server looks further until there are enough.
     */
    public var candidates: Int? = null

    /**
     * Searches for the words of a text, in a column with [ColumnSettings.search] (server 1.9.0 or
     * newer). Several searches in one are combined like those of several vectors, see [fusion].
     * With [all], every word must be there.
     */
    public fun match(column: String, text: String, weight: Double = 1.0, all: Boolean = false) {
        steps += { query ->
            query.match(column, text) { m ->
                m.weight(weight)
                if (all) m.all()
            }
        }
    }

    /** Searches a sparse column (server 1.9.0 or newer): see [sparseVector]. */
    public fun match(column: String, vector: SparseVector, weight: Double = 1.0) {
        steps += { query -> query.match(column, vector) { m -> m.weight(weight) } }
    }

    /** The columns that hits have, or `"*"` for all (server 1.9.0 or newer). Default: none. */
    public fun select(vararg columns: String) {
        steps += { it.select(*columns) }
    }

    /**
     * Only documents with these values (server 1.9.0 or newer):
     * `where { "price" lt 60; "brand" isIn listOf("acme", "other") }`.
     */
    public fun where(conditions: WhereBuilder.() -> Unit) {
        val filter = WhereBuilder().apply(conditions).filter ?: return
        steps += { it.where(filter) }
    }

    /**
     * By columns instead of the score (server 1.9.0 or newer): `"price"`, or `"-price"` for the
     * highest first. `"score"` is possible too. Those given first count most.
     */
    public fun sort(vararg keys: String) {
        steps += { it.sort(*keys) }
    }

    /**
     * Only the best [size] documents with each value (server 1.9.0 or newer), for example to show
     * every product once. [topK] and [offset] count groups then. See [Hits.groups].
     */
    public fun groupBy(column: String, size: Int = 1) {
        grouped = true
        steps += { it.groupBy(column, size) }
    }

    /**
     * Adds numbers of each group, or of all without [groupBy] (server 1.9.0 or newer):
     * `aggregate("offers" to count(), "cheapest" to min("price"))`. See [Hits.groups].
     */
    public fun aggregate(vararg numbers: Pair<String, Aggregate>) {
        grouped = grouped || numbers.isNotEmpty()
        steps += { query -> numbers.forEach { (name, how) -> query.aggregate(name, how) } }
    }

    /** For [aggregate]: how many documents, or how many with a value in a column. */
    public fun count(column: String? = null): Aggregate =
        if (column == null) Aggregate.count() else Aggregate.count(column)

    /** For [aggregate]: the smallest value. */
    public fun min(column: String): Aggregate = Aggregate.min(column)

    /** For [aggregate]: the largest value. */
    public fun max(column: String): Aggregate = Aggregate.max(column)

    /** For [aggregate]: the sum. */
    public fun sum(column: String): Aggregate = Aggregate.sum(column)

    /** For [aggregate]: the mean. */
    public fun avg(column: String): Aggregate = Aggregate.avg(column)

    internal fun applyTo(query: Query) {
        query.topK(topK).tags(tags).fields(*fields.toTypedArray())
        efSearch?.let(query::efSearch)
        if (fastTags) query.fastTags()
        probes?.let(query::probes)
        offset?.let(query::offset)
        minScore?.let(query::minScore)
        fusion?.let(query::fusion)
        weights.forEach { (name, weight) -> query.weight(name, weight) }
        candidates?.let(query::candidates)
        steps.forEach { it(query) }
    }
}

/**
 * Conditions on columns, which all must be true. A missing value is only found by `eq null`. The
 * same comparison of a column with two values is not possible: use [isIn] or [notIn].
 */
@AsterDsl
public class WhereBuilder internal constructor() {
    internal var filter: Filter? = null
        private set

    private fun add(condition: Filter) {
        filter = filter?.and(condition) ?: condition
    }

    /** Equal; null: missing. */
    public infix fun String.eq(value: Any?): Unit = add(Filter.eq(this, value))

    /** Not equal; null: not missing. */
    public infix fun String.ne(value: Any?): Unit = add(Filter.ne(this, value))

    /** Less than. */
    public infix fun String.lt(value: Any): Unit = add(Filter.lt(this, value))

    /** Less than or equal. */
    public infix fun String.lte(value: Any): Unit = add(Filter.lte(this, value))

    /** Greater than. */
    public infix fun String.gt(value: Any): Unit = add(Filter.gt(this, value))

    /** Greater than or equal. */
    public infix fun String.gte(value: Any): Unit = add(Filter.gte(this, value))

    /** Any of these values. */
    public infix fun String.isIn(values: Collection<Any>): Unit = add(Filter.`in`(this, values))

    /** None of these values. */
    public infix fun String.notIn(values: Collection<Any>): Unit = add(Filter.notIn(this, values))

    /** A string or text that begins like this. */
    public infix fun String.hasPrefix(start: String): Unit = add(Filter.prefix(this, start))

    /** A string or text with this in it. */
    public infix fun String.hasPart(part: String): Unit = add(Filter.contains(this, part))

    /** One of these is enough: `anyOf({ "brand" eq "acme" }, { "stock" gt 0 })`. */
    public fun anyOf(vararg alternatives: WhereBuilder.() -> Unit) {
        val filters = alternatives.map {
            requireNotNull(WhereBuilder().apply(it).filter) { "an alternative without conditions" }
        }
        filters.reduceOrNull(Filter::or)?.let(::add)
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
