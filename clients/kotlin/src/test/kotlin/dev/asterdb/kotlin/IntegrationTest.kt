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
}
