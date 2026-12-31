package dev.asterdb.kotlin

import java.math.BigDecimal
import kotlin.time.Duration
import kotlin.time.Duration.Companion.hours
import kotlin.time.Duration.Companion.milliseconds
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import org.junit.jupiter.api.Assertions.assertArrayEquals
import org.junit.jupiter.api.Assertions.assertEquals
import org.junit.jupiter.api.Assertions.assertNull
import org.junit.jupiter.api.Assertions.assertThrows
import org.junit.jupiter.api.Assertions.assertTrue
import org.junit.jupiter.api.Assertions.fail
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable

/** Against a running server: ASTER_URL=http://127.0.0.1:8080 mvn test. */
@EnabledIfEnvironmentVariable(named = "ASTER_URL", matches = ".+")
class IntegrationTest {
    private val aster by lazy { Aster(System.getenv("ASTER_URL")) }

    private fun withCollection(
        name: String,
        test: suspend CoroutineScope.(AsterCollection) -> Unit,
    ) = runBlocking {
        val collection = aster.createCollection(name, dimension = 2, metric = Metric.L2)
        try {
            test(collection)
        } finally {
            collection.drop()
        }
    }

    private suspend fun assertStatus(status: Int, call: suspend () -> Unit) {
        try {
            call()
        } catch (e: AsterException) {
            assertEquals(status, e.status(), e.message)
            return
        }
        fail<Unit>("no exception")
    }

    @Test
    fun roundTrip() = withCollection("kotlin-round-trip") { col ->
        aster.health()
        col.upsert("a b", floatArrayOf(0f, 1f)) {
            tag("x")
            metadata = "say \"hi\""
            timestamp = 5
        }
        col.upsertAll(
            listOf(
                document("b", floatArrayOf(0f, 1.5f)),
                document("c", floatArrayOf(5f, 5f)) { tag("x", "y") },
            )
        )

        val stored = col.get("a b")!!
        assertArrayEquals(floatArrayOf(0f, 1f), stored.vector)
        assertEquals(listOf("x"), stored.tags)
        assertEquals("say \"hi\"", stored.metadata)
        assertEquals(5L, stored.timestamp)

        suspend fun ids(build: SearchBuilder.() -> Unit) =
            col.search(floatArrayOf(0f, 1f), build).map { it.id }
        assertEquals(listOf("a b", "b"), ids { topK = 2; efSearch = 64 })
        assertEquals(listOf("a b", "c"), ids { tag("x") })
        assertEquals(listOf("c"), ids { tag("x", "y"); fastTags = true })
        assertEquals(3, col.search(floatArrayOf(0f, 1f)).size)

        col.flush()
        col.delete("b")
        assertNull(col.get("b"))
    }

    @Test
    fun searchesRunConcurrently() = withCollection("kotlin-concurrent") { col ->
        val docs = List(200) { document("d$it", floatArrayOf(it.toFloat(), 0f)) }
        col.upsertAll(docs)
        val found = docs.map { async { col.search(it.vector) { topK = 1 } } }.awaitAll()
        assertEquals(docs.map { it.id }, found.map { it.single().id })
    }

    @Test
    fun configurationAndManagement() = runBlocking {
        val col =
            aster.createCollection("kotlin-managed", dimension = 2, metric = Metric.L2) {
                hnswM = 8
                hnswEfConstruction = 50
                maxVectors = 1
            }
        try {
            val info = CollectionInfo("kotlin-managed", 2, Metric.L2, 8, 50, 64, 1, 0, 0, 0)
            assertEquals(info, col.info())
            assertTrue(info in aster.listCollections())

            col.upsert("a", floatArrayOf(1f, 0f))
            assertStatus(429) { col.upsert("b", floatArrayOf(0f, 1f)) }
            val changed = col.configure {
                maxVectors = 0
                maxQps = 1000
                memoryBudgetBytes = 100_000_000
                storageQuotaBytes = 1_000_000
                hnswEfSearch = 100
            }
            val expected =
                CollectionInfo(
                    "kotlin-managed", 2, Metric.L2, 8, 50, 100, 0, 100_000_000, 1000, 1_000_000)
            assertEquals(expected, changed)
            col.upsert("b", floatArrayOf(0f, 1f))
            assertStatus(400) { col.configure {} }

            assertTrue(aster.flushAll() >= 1)
            assertEquals(0, col.stats().bufferedDocuments)
            col.delete("a")
            col.flush()
            col.compact()
            val stats = col.stats()
            assertEquals(1L to 1L, stats.vectors to stats.segments)
            assertTrue(aster.usage().upserts >= 2)
        } finally {
            col.drop()
        }
    }

    @Test
    fun pagesAndSimilarDocuments() = withCollection("kotlin-pages") { col ->
        col.upsertAll(List(4) { document("d$it", floatArrayOf(it.toFloat(), 0f)) })
        val origin = floatArrayOf(0f, 0f)
        assertEquals(
            listOf("d1", "d2"), col.search(origin) { offset = 1; topK = 2 }.map { it.id })
        assertEquals(listOf("d0", "d1"), col.search(origin) { minScore = -1.5 }.map { it.id })
        assertEquals(listOf("d1", "d2", "d3"), col.searchLike("d0").map { it.id })
        assertEquals(emptyMap<String, Double>(), col.searchLike("d0").first().scores)
        assertStatus(404) { col.searchLike("nobody") }
    }

    @Test
    fun namedVectors() = runBlocking {
        val col =
            aster.createCollection("kotlin-named") {
                vector("title", dimension = 2)
                vector("image", dimension = 3, metric = Metric.L2) {
                    index = Index.IVF
                    encoding = Encoding.INT8
                    ivfLists = 4
                    ivfProbes = 2
                }
                vector("graph", dimension = 1) {
                    hnswM = 8
                    hnswEfConstruction = 50
                    hnswEfSearch = 70
                }
                hnswM = 20
            }
        try {
            val info = col.info()
            assertEquals(6 to Metric.UNKNOWN, info.dimension to info.metric)
            val expected =
                mapOf(
                    "title" to
                        VectorInfo(
                            2, Metric.COSINE, Index.HNSW, Encoding.FLOAT32, 20, 128, 64, 0, 0),
                    "image" to
                        VectorInfo(3, Metric.L2, Index.IVF, Encoding.INT8, 0, 0, 0, 4, 2),
                    "graph" to
                        VectorInfo(
                            1, Metric.COSINE, Index.HNSW, Encoding.FLOAT32, 8, 50, 70, 0, 0),
                )
            assertEquals(expected, info.vectors)
            assertTrue(info in aster.listCollections())
            assertEquals(5, col.configure { ivfProbes = 5 }.vectors["image"]?.ivfProbes)

            val near = mapOf("title" to floatArrayOf(1f, 0f), "image" to floatArrayOf(1f, 0f, 0f))
            val title = document("title", near - "image") { timestamp = 7 }
            col.upsertAll(listOf(title, document("image", near - "title")))
            col.upsert(
                "both",
                mapOf("title" to floatArrayOf(1f, 0.2f), "image" to floatArrayOf(1f, 0f, 0.2f)),
            ) {
                tag("x")
            }
            col.upsert(
                "far", mapOf("title" to floatArrayOf(-1f, 0f), "image" to floatArrayOf(-1f, 0f, 0f)))
            assertEquals(title, col.get("title"))

            assertEquals(
                listOf("title", "both", "far"), col.search(near - "image").map { it.id })
            val best = col.search(near).first()
            assertEquals("both" to setOf("title", "image"), best.id to best.scores.keys)
            val weighted =
                col.search(near) {
                    weight("image", 3.0)
                    fusion = Fusion.SCORE
                }
            assertEquals(listOf("both", "image", "far", "title"), weighted.map { it.id })
            val like =
                col.searchLike("both") {
                    fields("image")
                    probes = 9
                }
            assertEquals(listOf("image", "far"), like.map { it.id })
            assertStatus(400) { col.search(floatArrayOf(1f, 0f)) }
        } finally {
            col.drop()
        }
    }

    @Test
    fun metricsIndexesAndEncodings() = runBlocking {
        val col =
            aster.createCollection("kotlin-ivf", dimension = 2, metric = Metric.L1) {
                index = Index.IVF
                encoding = Encoding.INT10
                ivfLists = 2
                ivfProbes = 1
            }
        try {
            col.upsert("a", floatArrayOf(1f, 2f))
            val info = col.info()
            assertEquals(
                listOf(Metric.L1, Index.IVF, Encoding.INT10, 2, 1),
                listOf(info.metric, info.index, info.encoding, info.ivfLists, info.ivfProbes))
            assertEquals(2, col.configure { ivfProbes = 2 }.ivfProbes)
            assertEquals(-1.0, col.search(floatArrayOf(1f, 1f)).single().score)
        } finally {
            col.drop()
        }
        for (metric in listOf(Metric.HAMMING, Metric.JACCARD)) {
            val bits =
                aster.createCollection("kotlin-bits", dimension = 2, metric = metric) {
                    index = Index.FLAT
                }
            try {
                bits.upsert("a", floatArrayOf(1f, 0f))
                val info = bits.info()
                assertEquals(
                    listOf(metric, Index.FLAT, Encoding.BITS),
                    listOf(info.metric, info.index, info.encoding))
                assertEquals("a", bits.search(floatArrayOf(1f, 1f)).single().id)
            } finally {
                bits.drop()
            }
        }
    }

    @Test
    fun columns() = runBlocking {
        val col =
            aster.createCollection("kotlin-columns", dimension = 2, metric = Metric.L2) {
                column("title", ColumnType.STRING) {
                    stemmer = Stemmer.ENGLISH
                    englishStopwords = true
                }
                column("price", ColumnType.FLOAT)
                column("stock", ColumnType.INT)
                column("debt", ColumnType.BIGNUMBER)
                column("brand", ColumnType.STRING)
                column("extra", ColumnType.JSON)
                column("terms", ColumnType.SPARSE)
            }
        try {
            val columns = col.info().columns
            assertEquals(
                listOf("title", "price", "stock", "debt", "brand", "extra", "terms"),
                columns.keys.toList())
            assertEquals(ColumnInfo(ColumnType.FLOAT), columns["price"])
            assertEquals(
                listOf(true, Stemmer.ENGLISH, listOf("_english_")),
                columns["title"]!!.let { listOf(it.search, it.stemmer, it.stopwords) })

            val extra = mapOf("k \"q\"" to listOf(1, null, 0.5, "ü😀\n", true))
            val terms = sparseVector(7 to 1.5, 3 to 0.5)
            col.upsert("a", floatArrayOf(1f, 0f)) {
                columns("title" to "The desk lamps", "price" to 9.5, "stock" to (1L shl 53) + 1)
                columns("debt" to BigDecimal("12345678901234567890.50"), "brand" to "acme")
                columns("extra" to extra, "terms" to terms)
            }
            col.upsertAll(
                listOf(
                    document("b", floatArrayOf(2f, 0f)) {
                        columns("title" to "Lamp", "price" to 20, "brand" to "acme")
                    },
                    document("c", floatArrayOf(3f, 0f)) {
                        columns("title" to "chair", "price" to 15, "brand" to "say \"ü\"")
                        columns("extra" to null)
                    },
                    document("d", floatArrayOf(4f, 0f)) {
                        columns("terms" to sparseVector(3 to 2))
                    },
                )
            )
            val stored = col.get("a")!!.columns
            assertEquals("The desk lamps", stored["title"])
            assertEquals(9.5, stored.getDouble("price"))
            assertEquals(9007199254740993, stored.getLong("stock"))
            assertEquals(BigDecimal("12345678901234567890.5"), stored.getDecimal("debt"))
            assertEquals(terms, stored.getSparse("terms"))
            assertEquals(Values.of(mapOf("extra" to extra))["extra"], stored["extra"])
            assertEquals(20.0, col.get("b")!!.columns.getDouble("price"))

            val origin = floatArrayOf(1f, 0f)
            suspend fun ids(build: SearchBuilder.() -> Unit) = col.search(origin, build).map { it.id }
            suspend fun found(build: WhereBuilder.() -> Unit) = ids { where(build) }
            assertEquals(listOf("b", "a"), col.search { match("title", "the lamp") }.map { it.id })
            assertEquals(
                listOf("a"), col.search { match("title", "desk lamp", all = true) }.map { it.id })
            assertEquals(
                listOf("d", "a"),
                col.search { match("terms", sparseVector(3 to 1)) }.map { it.id })
            val both =
                col.search(origin) {
                    weight(0.5)
                    match("title", "chair", weight = 3.0)
                }
            assertEquals("c" to setOf("vector", "title"), both[0].id to both[0].scores.keys)

            assertEquals(listOf("a", "c"), found { "price" lt 16 })
            assertEquals(listOf("b"), found { "price" gt 9.5; "price" lte 20; "brand" eq "acme" })
            assertEquals(listOf("b", "c"), found { "price" gte 15 })
            assertEquals(listOf("c"), found { "brand" isIn listOf("say \"ü\"") })
            assertEquals(listOf("a", "b"), found { "brand" notIn listOf("say \"ü\"") })
            assertEquals(listOf("d"), found { "brand" eq null })
            assertEquals(listOf("a", "b", "c"), found { "brand" ne null })
            assertEquals(
                listOf("a", "d"),
                found { anyOf({ "brand" eq null }, { "brand" eq "acme"; "price" lt 10 }) })
            assertEquals(
                listOf("d"),
                found { "price" eq null; anyOf({ "brand" eq null }, { "title" eq "Lamp" }) })
            assertEquals(listOf("a"), found { "stock" eq 9007199254740993 })
            assertEquals(emptyList<String>(), found { "stock" eq 9007199254740992 })
            assertEquals(listOf("a"), found { "debt" eq BigDecimal("12345678901234567890.5") })
            assertEquals(listOf("b"), found { "title" hasPrefix "Lam" })
            assertEquals(listOf("a", "b"), found { "title" hasPart "am" })
            assertEquals(listOf("a", "b", "c", "d"), found {})

            assertEquals(listOf("b", "c", "a", "d"), ids { sort("-price") })
            assertEquals(listOf("b", "a"), ids { sort("-price"); candidates = 2 })
            val selected = col.search(origin) { select("stock", "terms"); topK = 1 }.single()
            assertEquals(setOf("stock", "terms"), selected.columns.asMap().keys)
            assertEquals(9007199254740993, selected.columns.getLong("stock"))
            assertEquals(stored, col.search(origin) { select("*") }.first().columns)

            val hits =
                col.search(origin) {
                    groupBy("brand", size = 2)
                    aggregate("n" to count(), "cheapest" to min("price"), "last" to max("title"))
                    aggregate("mean" to avg("price"), "all" to sum("stock"), "k" to count("title"))
                    select("price")
                }
            assertEquals(listOf("a", "b", "c", "d"), hits.map { it.id })
            assertEquals(listOf("acme", "say \"ü\"", null), hits.groups.map { it.value })
            assertEquals(listOf("a", "b"), hits.groups[0].hits.map { it.id })
            assertEquals(2, hits.groups[0].count)
            assertEquals(
                Values.of(
                    mapOf(
                        "n" to 2, "cheapest" to 9.5, "last" to "The desk lamps", "mean" to 14.75,
                        "all" to 9007199254740993, "k" to 2)),
                hits.groups[0].aggregates)
            assertNull(hits.groups[2].aggregates.getDouble("cheapest"))
            assertEquals(listOf("a", "c", "d"), ids { groupBy("brand") })
            val all = col.search(origin) { aggregate("n" to count()) }
            assertEquals(4L, all.groups.single().aggregates.getLong("n"))
            assertEquals(4, all.size)
            // Still a list like any other.
            val plain: List<Hit> = col.search(origin)
            assertEquals(plain.toList(), plain)
            assertEquals(plain, plain.toList())
            assertEquals(emptyList<Group>(), col.search(origin).groups)

            assertStatus(400) { found { "nope" eq 1 } }
            assertStatus(400) { col.search {} }
            assertThrows(IllegalArgumentException::class.java) {
                document("x") { columns("price" to Double.NaN) }
            }
        } finally {
            col.drop()
        }
    }

    @Test
    fun collectionsWithoutVectors() = runBlocking {
        val col =
            aster.createCollection("kotlin-texts") {
                column("body", ColumnType.TEXT) {
                    tokenizer = Tokenizer.PREFIX
                    stopwords("inc")
                    englishStopwords = true
                    lowercase = true
                    foldAccents = false
                    turkish = true
                    minLength = 2
                    maxLength = 30
                    minPrefix = 3
                    maxPrefix = 10
                    k1 = 1.5
                    b = 0.5
                }
                column("plain", ColumnType.TEXT) { search = true }
            }
        try {
            val body =
                ColumnInfo(
                    ColumnType.TEXT, true, Tokenizer.PREFIX, Stemmer.NONE,
                    listOf("_english_", "inc"), true, false, true, 2, 30, 3, 10, 1.5, 0.5)
            assertEquals(body, col.info().columns["body"])
            assertTrue(col.info().columns["plain"]!!.search)
            col.upsert("1") { columns("body" to "hello world") }
            assertEquals(listOf("1"), col.search { match("body", "Worl") }.map { it.id })
            assertEquals(0, col.get("1")!!.vector.size)
        } finally {
            col.drop()
        }
    }

    @Test
    fun timeToLive() = runBlocking {
        val col = aster.createCollection("kotlin-ttl", dimension = 1) { ttl = 1.hours }
        try {
            val one = floatArrayOf(1f)
            assertEquals(3600, col.info().ttl.toSeconds())
            col.upsert("hour", one)
            col.upsert("short", one) { ttl = 10.milliseconds }
            col.upsert("stays", one) { ttl = Duration.ZERO }
            col.upsert("forever", one) { ttl = Duration.INFINITE }
            assertNull(col.get("stays")!!.expiresAt)
            assertNull(col.get("forever")!!.expiresAt)
            val hour = col.get("hour")!!
            assertEquals(3600, hour.expiresAt.epochSecond - hour.timestamp / 1_000_000)
            assertEquals(0, col.configure { ttl = Duration.ZERO }.ttl.toSeconds())
            delay(1100)
            assertNull(col.get("short"))
            assertEquals(setOf("hour", "stays", "forever"), col.search(one).map { it.id }.toSet())
        } finally {
            col.drop()
        }
    }

    @Test
    fun queries() = runBlocking {
        val named = Aster(System.getenv("ASTER_URL")) { name = "kotlin tests" }
        assertEquals(emptyList<RunningQuery>(), named.queries("kotlin tests"))
        assertTrue(named.queries().none { it.client == "kotlin tests" })
        assertEquals(0, named.stopQueries("kotlin tests"))
        assertStatus(404) { named.stopQuery("nothing") }
    }

    @Test
    fun errors() = withCollection("kotlin-errors") { col ->
        assertStatus(400) { col.upsert("bad", floatArrayOf(1f)) }
        assertStatus(404) { aster.collection("kotlin-none").search(floatArrayOf(1f)) }
        assertStatus(0) { col.search(floatArrayOf(Float.NaN, 0f)) }
        assertStatus(0) { Aster("http://127.0.0.1:1") { timeout = 500.milliseconds }.health() }
    }

    @Test
    @EnabledIfEnvironmentVariable(named = "ASTER_AUTH_URL", matches = ".+")
    fun apiKey() = runBlocking {
        val url = System.getenv("ASTER_AUTH_URL")
        assertStatus(401) { Aster(url).createCollection("kotlin-auth", dimension = 1) }
        Aster(url) { apiKey = System.getenv("ASTER_AUTH_KEY") }
            .createCollection("kotlin-auth", dimension = 1)
            .drop()
    }

    @Test
    fun metricsAndFailover() = runBlocking {
        val url = System.getenv("ASTER_URL")
        assertTrue(aster.metrics().contains("aster_build_info"))
        Aster("http://127.0.0.1:1") {
            urls = listOf(url)
            timeout = 1_000.milliseconds
        }.health()
        val auth = System.getenv("ASTER_AUTH_URL")
        if (!auth.isNullOrEmpty()) {
            assertStatus(401) { Aster(auth) { urls = listOf(url) }.usage() }
        }
    }

    @Test
    @EnabledIfEnvironmentVariable(named = "ASTER_CLUSTER_URL", matches = ".+")
    fun cluster() = runBlocking {
        val client =
            Aster(System.getenv("ASTER_CLUSTER_URL")) { apiKey = System.getenv("ASTER_AUTH_KEY") }
        val cluster = client.cluster()
        assertEquals(listOf("n1", "n2", "n3"), cluster.nodes().map { it.id() })
        assertEquals("east", cluster.nodes().last().datacenter())
        assertEquals("rack3", cluster.nodes().last().rack())
        assertTrue(cluster.settled())
        assertStatus(404) { client.removeNode("missing", force = true) }
        val copies = mapOf("west" to 1, "east" to 1)
        val col =
            client.createCollection("kotlin-cluster", dimension = 2, metric = Metric.L2) {
                datacenters = copies
                writeConsistency = Consistency.EACH_QUORUM
                readConsistency = Consistency.LOCAL_QUORUM
            }
        try {
            val info = col.info()
            assertEquals(listOf(2, 2), listOf(info.replicationFactor(), info.replicas().size))
            assertEquals(copies, info.datacenters())
            assertEquals(Consistency.EACH_QUORUM, info.writeConsistency())
            assertEquals(Consistency.LOCAL_QUORUM, info.readConsistency())
            val careful = col.withConsistency(Consistency.EACH_QUORUM)
            careful.upsert("a", floatArrayOf(1f, 0f))
            assertEquals("a", careful.search(floatArrayOf(1f, 0f)).single().id)
            assertEquals("a", careful.get("a")?.id)
            val changed = col.configure {
                maxVectors = 100
                virtualNodes = 2
                readConsistency = Consistency.LOCAL_ONE
            }
            assertEquals(2, changed.replicationFactor)
            assertEquals(Consistency.LOCAL_ONE, changed.readConsistency)
            assertEquals(2, if (changed.resizingTo == 0) changed.virtualNodes else changed.resizingTo)
            val split =
                client.createCollection("kotlin-parts", dimension = 2, metric = Metric.L2) {
                    virtualNodes = 8
                }
            try {
                assertEquals(8, split.info().virtualNodes)
                split.upsertAll(List(50) { document("$it", floatArrayOf(1f, it.toFloat())) })
                val near = split.search(floatArrayOf(1f, 0f)) { topK = 3 }
                assertEquals(listOf("0", "1", "2"), near.map { it.id })
            } finally {
                split.drop()
            }
        } finally {
            col.drop()
        }
    }
}
