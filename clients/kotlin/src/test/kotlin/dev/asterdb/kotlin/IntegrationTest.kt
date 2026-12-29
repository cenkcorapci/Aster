package dev.asterdb.kotlin

import kotlin.time.Duration.Companion.milliseconds
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.runBlocking
import org.junit.jupiter.api.Assertions.assertArrayEquals
import org.junit.jupiter.api.Assertions.assertEquals
import org.junit.jupiter.api.Assertions.assertNull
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
        assertEquals(listOf("c"), ids { tag("x", "y") })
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
                encoding = Encoding.FLOAT16
                ivfLists = 2
                ivfProbes = 1
            }
        try {
            col.upsert("a", floatArrayOf(1f, 2f))
            val info = col.info()
            assertEquals(
                listOf(Metric.L1, Index.IVF, Encoding.FLOAT16, 2, 1),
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
    @EnabledIfEnvironmentVariable(named = "ASTER_CLUSTER_URL", matches = ".+")
    fun cluster() = runBlocking {
        val client =
            Aster(System.getenv("ASTER_CLUSTER_URL")) { apiKey = System.getenv("ASTER_AUTH_KEY") }
        assertEquals(listOf("n1", "n2", "n3"), client.cluster().nodes().map { it.id() })
        val col =
            client.createCollection("kotlin-cluster", dimension = 2, metric = Metric.L2) {
                replicationFactor = 2
                writeConsistency = Consistency.ALL
                readConsistency = Consistency.ONE
            }
        try {
            val info = col.info()
            assertEquals(listOf(2, 2), listOf(info.replicationFactor(), info.replicas().size))
            assertEquals(Consistency.ALL, info.writeConsistency())
            assertEquals(Consistency.ONE, info.readConsistency())
            val careful = col.withConsistency(Consistency.ALL)
            careful.upsert("a", floatArrayOf(1f, 0f))
            assertEquals("a", careful.search(floatArrayOf(1f, 0f)).single().id)
            assertEquals("a", careful.get("a")?.id)
            val changed = col.configure {
                replicationFactor = 3
                readConsistency = Consistency.QUORUM
            }
            assertEquals(3, changed.replicationFactor())
            assertEquals(Consistency.QUORUM, changed.readConsistency())
        } finally {
            col.drop()
        }
    }
}
