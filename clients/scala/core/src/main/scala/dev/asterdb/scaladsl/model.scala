package dev.asterdb.scaladsl

import java.time.Instant

import scala.concurrent.duration.FiniteDuration

/** How vectors are compared. A higher score is better for all of them. */
sealed trait Metric extends Product with Serializable
object Metric {
  case object Cosine extends Metric
  case object L2 extends Metric
  case object Dot extends Metric
  case object L1 extends Metric

  /** For vectors of only 0 and 1: counts the values that differ. */
  case object Hamming extends Metric

  /** For vectors of only 0 and 1: shared ones / ones in either. */
  case object Jaccard extends Metric

  /** Only in a [[CollectionInfo]]: each named vector has its own metric, or this
    * client does not know the metric.
    */
  case object Unknown extends Metric
}

/** How vectors are searched. */
sealed trait Index extends Product with Serializable
object Index {

  /** A graph. The fastest, and the default. */
  case object Hnsw extends Index

  /** Groups of near vectors. Takes the least memory and is quick to build. */
  case object Ivf extends Index

  /** No index: exact, but reads every vector. */
  case object Flat extends Index

  /** Only in a [[CollectionInfo]]: each named vector has its own index, or this
    * client does not know the index.
    */
  case object Unknown extends Index
}

/** How vectors are stored: the smaller, the less precise. */
sealed trait Encoding extends Product with Serializable
object Encoding {

  /** 4 bytes per value, exact. The default. */
  case object Float32 extends Encoding

  /** 2 bytes per value, practically exact. */
  case object Float16 extends Encoding

  /** 1.25 bytes per value, between the two around it (server 1.10.0 or newer). */
  case object Int10 extends Encoding

  /** 1 byte per value, with a small loss. */
  case object Int8 extends Encoding

  /** 1 bit per value, with a large loss. */
  case object Binary extends Encoding

  /** 1 bit per value, exact. Always used for `Hamming` and `Jaccard`. */
  case object Bits extends Encoding

  /** Only in a [[CollectionInfo]]: each named vector has its own encoding, or
    * this client does not know the encoding.
    */
  case object Unknown extends Encoding
}

/** How many replicas in a cluster a request waits for (server 1.8.0 or newer). */
sealed trait Consistency extends Product with Serializable
object Consistency {

  /** The fastest. A read may miss a write that has just been made. */
  case object One extends Consistency

  /** More than half. Reads see all earlier writes if both use it. The default. */
  case object Quorum extends Consistency

  /** Every replica: fails while one of them is down. */
  case object All extends Consistency

  case object LocalOne extends Consistency
  case object LocalQuorum extends Consistency
  case object EachQuorum extends Consistency
}

/** How a search over several named vectors combines their scores. */
sealed trait Fusion extends Product with Serializable
object Fusion {

  /** By the position a document has in each vector. The default. */
  case object Rank extends Fusion

  /** By the weighted mean of the scores, each mapped to 0 to 1. */
  case object Score extends Fusion
}

/** A stored vector, or several named ones, and values in columns. The newest timestamp (microseconds)
  * wins; None means now.
  *
  * {{{
  * Document("sku-1", Seq(0.1f, 0.2f, 0.3f)).tagged("sale").describedAs("Lamp")
  * Document.named("sku-1", "title" -> title, "image" -> image)
  * Document("sku-1", vector).having("price" -> 49.5).expiringAfter(7.days)
  * }}}
  *
  * @param vector empty if the vectors are named, or if there are only columns
  * @param columns values by the name of the column
  * @param ttl after this time the document vanishes; zero: never, None: what the
  *   collection says. Not in documents from the server
  * @param expiresAt only in documents from the server: when it vanishes, if it
  *   does. Writing the document again starts its time again, with `ttl`
  */
final case class Document(
    id: String,
    vector: Seq[Float],
    tags: Seq[String] = Nil,
    metadata: String = "",
    timestamp: Option[Long] = None,
    vectors: Map[String, Seq[Float]] = Map.empty,
    columns: Map[String, Value] = Map.empty,
    ttl: Option[FiniteDuration] = None,
    expiresAt: Option[Instant] = None
) {

  /** A copy with more values in columns (server 1.9.0 or newer). */
  def having(more: (String, Value)*): Document = copy(columns = columns ++ more)

  /** A copy that vanishes after this time, rounded up to seconds (server 1.9.0
    * or newer). Zero: never.
    */
  def expiringAfter(time: FiniteDuration): Document = copy(ttl = Some(time))

  /** A copy with more tags. */
  def tagged(more: String*): Document = copy(tags = tags ++ more)

  /** A copy with this free text as metadata. */
  def describedAs(text: String): Document = copy(metadata = text)

  /** A copy written at this time, in microseconds. */
  def writtenAt(microseconds: Long): Document = copy(timestamp = Some(microseconds))
}

object Document {

  /** A document with named vectors (server 1.7.0 or newer). */
  def named(id: String, vectors: (String, Seq[Float])*): Document =
    Document(id, Nil, vectors = vectors.toMap)

  /** A document without a vector, in a collection that has columns (server 1.9.0
    * or newer).
    */
  def columns(id: String, values: (String, Value)*): Document =
    Document(id, Nil, columns = values.toMap)

  /** Matches documents by all but their named vectors and columns. */
  def unapply(d: Document): Some[(String, Seq[Float], Seq[String], String, Option[Long])] =
    Some((d.id, d.vector, d.tags, d.metadata, d.timestamp))
}

/** A search. A plain value: keep it, refine it, run it on any collection.
  *
  * {{{
  * Query(Seq(0.1f, 0.2f, 0.3f)).top(5).tagged("sale")
  * Query.named("title" -> title, "image" -> image).weighted("title" -> 2.0)
  * Query.like("sku-1").skipping(10)
  * Query.matching(Match("title", "desk lamp")).filteredBy(Column("price") < 60)
  * }}}
  */
final case class Query(
    vector: Seq[Float],
    topK: Int = 10,
    efSearch: Option[Int] = None,
    tags: Seq[String] = Nil,
    vectors: Map[String, Seq[Float]] = Map.empty,
    like: Option[String] = None,
    offset: Option[Int] = None,
    minScore: Option[Double] = None,
    probes: Option[Int] = None,
    weights: Map[String, Double] = Map.empty,
    fusion: Option[Fusion] = None,
    fields: Seq[String] = Nil,
    matches: Seq[Match] = Nil,
    weight: Option[Double] = None,
    select: Seq[String] = Nil,
    candidates: Option[Int] = None,
    where: Option[Filter] = None,
    sort: Seq[String] = Nil,
    groupBy: Option[String] = None,
    groupSize: Int = 1,
    aggregates: Map[String, Aggregate] = Map.empty,
    fastTags: Boolean = false
) {

  /** Also searches columns (server 1.9.0 or newer). Several searches in one are
    * combined like those of several vectors, see `fusedBy`.
    */
  def matching(more: Match*): Query = copy(matches = matches ++ more)

  /** How much the vector without a name counts beside `matching`. Default 1. */
  def weighing(weight: Double): Query = copy(weight = Some(weight))

  /** The columns that hits have, or `"*"` for all (server 1.9.0 or newer).
    * Default: none.
    */
  def selecting(columns: String*): Query = copy(select = select ++ columns)

  /** How many of the best the steps below choose from, up to 10,000 (server
    * 1.9.0 or newer). Default: the server looks further until there are enough.
    */
  def among(count: Int): Query = copy(candidates = Some(count))

  /** Only documents with these values (server 1.9.0 or newer). After a second
    * call, both must be true.
    */
  def filteredBy(filter: Filter): Query = copy(where = Some(where.fold(filter)(_ && filter)))

  /** By columns instead of the score (server 1.9.0 or newer): `"price"`, or
    * `"-price"` for the highest first. `"score"` is possible too. Those given
    * first count most.
    */
  def sortedBy(keys: String*): Query = copy(sort = sort ++ keys)

  /** Only the best `size` documents with each value (server 1.9.0 or newer), for
    * example to show every product once. `top` and `skipping` count groups then.
    * See `Collection.searchGroups`.
    */
  def groupedBy(column: String, size: Int = 1): Query =
    copy(groupBy = Some(column), groupSize = size)

  /** Adds numbers of each group, or of all without `groupedBy` (server 1.9.0 or
    * newer), for `Collection.searchGroups`.
    */
  def computing(more: (String, Aggregate)*): Query = copy(aggregates = aggregates ++ more)

  /** How many documents to return. */
  def top(count: Int): Query = copy(topK = count)

  /** Higher finds more of the true neighbours and takes longer. */
  def exploring(ef: Int): Query = copy(efSearch = Some(ef))

  /** Only documents that carry all of these tags. */
  def tagged(more: String*): Query = copy(tags = tags ++ more)

  /** Only documents that carry all of these tags, found through the `Hnsw` index
    * where that is faster (server 1.10.0 or newer). That is when many documents
    * carry them. Like a search without tags it may then miss one; `tagged` is
    * exact.
    */
  def taggedFast(more: String*): Query = copy(tags = tags ++ more, fastTags = true)

  /** Leaves out this many of the best, to get the next page (server 1.7.0 or
    * newer).
    */
  def skipping(count: Int): Query = copy(offset = Some(count))

  /** Only documents that score at least this much (server 1.7.0 or newer). */
  def scoringAtLeast(score: Double): Query = copy(minScore = Some(score))

  /** Same as `exploring` for an `Ivf` index: how many lists to read. */
  def probing(lists: Int): Query = copy(probes = Some(lists))

  /** How much each named vector counts when several are searched. Default 1. */
  def weighted(more: (String, Double)*): Query = copy(weights = weights ++ more)

  /** How the scores of several named vectors become one. Default `Rank`. */
  def fusedBy(method: Fusion): Query = copy(fusion = Some(method))

  /** With `Query.like`: the named vectors to compare. Default: all. */
  def comparing(names: String*): Query = copy(fields = fields ++ names)
}

object Query {

  /** Near all of these named vectors (server 1.7.0 or newer). */
  def named(vectors: (String, Seq[Float])*): Query = Query(Nil, vectors = vectors.toMap)

  /** Near a stored document, which is not among the hits (server 1.7.0 or
    * newer). The search fails with status 404 if there is no such document.
    */
  def like(id: String): Query = Query(Nil, like = Some(id))

  /** In columns only (server 1.9.0 or newer). */
  def matching(matches: Match*): Query = Query(Nil, matches = matches)

  /** Matches the parts that every search has. */
  def unapply(q: Query): Some[(Seq[Float], Int, Option[Int], Seq[String])] =
    Some((q.vector, q.topK, q.efSearch, q.tags))
}

/** A search result. A higher score is better for every metric.
  *
  * @param scores after several searches in one, the score in each vector and
  *   column the document has; otherwise empty. `vector` is the vector without a
  *   name
  * @param columns those that `Query.selecting` asked for
  */
final case class Hit(
    id: String,
    score: Double,
    scores: Map[String, Double] = Map.empty,
    columns: Map[String, Value] = Map.empty
)

object Hit {

  /** Matches `Hit(id, score)`. */
  def unapply(h: Hit): Some[(String, Double)] = Some((h.id, h.score))
}

/** A named vector of a collection. None keeps the default, for numbers that of
  * the collection. In a [[CollectionInfo]], None means that the setting does
  * not apply or that the server chooses.
  *
  * {{{
  * VectorSettings(512, Metric.L2).withIndex(Index.Ivf).withEncoding(Encoding.Int8)
  * }}}
  */
final case class VectorSettings(
    dimension: Int,
    metric: Metric = Metric.Cosine,
    index: Option[Index] = None,
    encoding: Option[Encoding] = None,
    hnswM: Option[Int] = None,
    hnswEfConstruction: Option[Int] = None,
    hnswEfSearch: Option[Int] = None,
    ivfLists: Option[Int] = None,
    ivfProbes: Option[Int] = None
) {

  /** Default `Hnsw`. */
  def withIndex(kind: Index): VectorSettings = copy(index = Some(kind))

  /** Default `Float32`. */
  def withEncoding(kind: Encoding): VectorSettings = copy(encoding = Some(kind))

  /** Links per node of the search graph. */
  def withHnswM(links: Int): VectorSettings = copy(hnswM = Some(links))

  /** Effort of building the search graph. */
  def withHnswEfConstruction(ef: Int): VectorSettings = copy(hnswEfConstruction = Some(ef))

  /** `efSearch` of queries that give none. */
  def withHnswEfSearch(ef: Int): VectorSettings = copy(hnswEfSearch = Some(ef))

  /** Groups per segment of an `Ivf` index. */
  def withIvfLists(lists: Int): VectorSettings = copy(ivfLists = Some(lists))

  /** `probes` of queries that give none. */
  def withIvfProbes(lists: Int): VectorSettings = copy(ivfProbes = Some(lists))
}

/** Settings of a collection. None keeps the default or, in `configure`, the
  * current value. Limits default to 0, which means unlimited; requests over a
  * limit fail with status 429.
  *
  * {{{
  * Settings().withHnswM(32).withMaxVectors(1000000)
  * }}}
  *
  * @param index None in a [[CollectionInfo]], which has its own `index`
  * @param encoding None in a [[CollectionInfo]], which has its own `encoding`
  * @param columns empty in a [[CollectionInfo]], which has its own `columns`
  * @param ttl None in a [[CollectionInfo]], which has its own `ttl`
  * @param virtualNodes None in a [[CollectionInfo]], which has its own
  *   `virtualNodes`
  */
final case class Settings(
    hnswM: Option[Int] = None,
    hnswEfConstruction: Option[Int] = None,
    hnswEfSearch: Option[Int] = None,
    maxVectors: Option[Long] = None,
    memoryBudgetBytes: Option[Long] = None,
    maxQps: Option[Long] = None,
    storageQuotaBytes: Option[Long] = None,
    index: Option[Index] = None,
    encoding: Option[Encoding] = None,
    ivfLists: Option[Int] = None,
    ivfProbes: Option[Int] = None,
    replicationFactor: Option[Int] = None,
    writeConsistency: Option[Consistency] = None,
    readConsistency: Option[Consistency] = None,
    columns: Map[String, ColumnSettings] = Map.empty,
    ttl: Option[FiniteDuration] = None,
    virtualNodes: Option[Int] = None,
    datacenters: Option[Map[String, Int]] = None
) {

  /** Adds a column that documents can have a value in (server 1.9.0 or newer).
    * Fixed once the collection exists.
    */
  def withColumn(name: String, kind: ColumnType): Settings =
    withColumn(name, ColumnSettings(kind))

  /** Adds a column with settings (server 1.9.0 or newer). Fixed once the
    * collection exists.
    *
    * {{{
    * withColumn("title", ColumnSettings(ColumnType.String).searchable)
    * }}}
    */
  def withColumn(name: String, column: ColumnSettings): Settings =
    copy(columns = columns + (name -> column))

  /** Documents written from now on vanish after this time, rounded up to
    * seconds, unless they have their own (server 1.9.0 or newer). Default zero:
    * never.
    */
  def withTtl(time: FiniteDuration): Settings = copy(ttl = Some(time))

  /** Splits the collection into this many parts, 1 to 64, that each find their
    * own nodes in a cluster. Default 1. Changing this starts a resize.
    */
  def withVirtualNodes(parts: Int): Settings = copy(virtualNodes = Some(parts))

  /** Copies by data center. An empty map clears the policy. */
  def withDatacenters(copies: Map[String, Int]): Settings = copy(datacenters = Some(copies))

  /** How many nodes of a cluster have a copy. Default that of the server, normally 3.
    */
  def withReplicationFactor(copies: Int): Settings = copy(replicationFactor = Some(copies))

  /** How many copies in a cluster a write waits for. Default `Quorum`.
    * Use `Collection.withConsistency` for individual requests.
    */
  def withWriteConsistency(level: Consistency): Settings = copy(writeConsistency = Some(level))

  /** How many copies a read or a search asks. Default `Quorum`.
    * Use `Collection.withConsistency` for individual requests.
    */
  def withReadConsistency(level: Consistency): Settings = copy(readConsistency = Some(level))

  /** Default `Hnsw`. Fixed once the collection exists. Named vectors have their
    * own. Server 1.7.0 or newer.
    */
  def withIndex(kind: Index): Settings = copy(index = Some(kind))

  /** Default `Float32`. Fixed once the collection exists. Named vectors have
    * their own. Server 1.7.0 or newer.
    */
  def withEncoding(kind: Encoding): Settings = copy(encoding = Some(kind))

  /** Groups per segment of an `Ivf` index. Default: the square root of the
    * number of vectors. Fixed once the collection exists.
    */
  def withIvfLists(lists: Int): Settings = copy(ivfLists = Some(lists))

  /** `probes` of queries that give none, for an `Ivf` index (server 1.7.0 or
    * newer). Default: a tenth of the lists, at least 8.
    */
  def withIvfProbes(lists: Int): Settings = copy(ivfProbes = Some(lists))

  /** Links per node of the search graph. Default 16. Fixed once the collection
    * exists.
    */
  def withHnswM(links: Int): Settings = copy(hnswM = Some(links))

  /** Effort of building the search graph. Default 128. Fixed once the
    * collection exists.
    */
  def withHnswEfConstruction(ef: Int): Settings = copy(hnswEfConstruction = Some(ef))

  /** `efSearch` of queries that give none. Default 64. */
  def withHnswEfSearch(ef: Int): Settings = copy(hnswEfSearch = Some(ef))

  /** Most documents the collection may hold. */
  def withMaxVectors(count: Long): Settings = copy(maxVectors = Some(count))

  /** Most memory for writes that are not on disk yet. */
  def withMemoryBudgetBytes(bytes: Long): Settings = copy(memoryBudgetBytes = Some(bytes))

  /** Most searches per second. */
  def withMaxQps(searches: Long): Settings = copy(maxQps = Some(searches))

  /** Largest size of the vectors: count x dimension x 4 bytes. */
  def withStorageQuotaBytes(bytes: Long): Settings = copy(storageQuotaBytes = Some(bytes))
}

object Settings {

  /** Matches the settings that every collection has. */
  def unapply(s: Settings): Some[
    (
        Option[Int],
        Option[Int],
        Option[Int],
        Option[Long],
        Option[Long],
        Option[Long],
        Option[Long]
    )
  ] = Some(
    (
      s.hnswM,
      s.hnswEfConstruction,
      s.hnswEfSearch,
      s.maxVectors,
      s.memoryBudgetBytes,
      s.maxQps,
      s.storageQuotaBytes
    )
  )
}

/** The configuration of a collection. Aster Cloud and servers before 1.6.0 do
  * not report the settings, which are then None.
  *
  * With named `vectors`, those have the metric, index, encoding and the `hnsw`
  * and `ivf` settings. Here they are then `Unknown` and None. So they are in a
  * collection without vectors.
  *
  * @param dimension with named vectors, the total
  * @param vectors the named vectors; empty if documents have a single vector
  * @param replicas the nodes that have a copy; empty without a cluster
  * @param moving whether copies are being moved to other nodes
  * @param columns what documents can have values in
  * @param ttl after this time new documents vanish that do not say otherwise;
  *   None: never
  * @param virtualNodes the parts that each find their own nodes
  * @param resizingTo target part count during a resize
  */
final case class CollectionInfo(
    name: String,
    dimension: Int,
    metric: Metric,
    settings: Settings,
    index: Index = Index.Hnsw,
    encoding: Encoding = Encoding.Float32,
    vectors: Map[String, VectorSettings] = Map.empty,
    replicas: Seq[String] = Nil,
    moving: Boolean = false,
    columns: Map[String, ColumnSettings] = Map.empty,
    ttl: Option[FiniteDuration] = None,
    virtualNodes: Int = 1,
    resizingTo: Option[Int] = None
)

object CollectionInfo {

  /** Matches the parts that every collection has. */
  def unapply(i: CollectionInfo): Some[(String, Int, Metric, Settings)] =
    Some((i.name, i.dimension, i.metric, i.settings))
}

/** Live numbers of a collection. Aster Cloud reports only `vectors` and
  * `segments`.
  *
  * @param vectors includes deleted and replaced documents until they are compacted
  * @param bufferedDocuments documents that are not in a segment yet
  * @param compactionBacklog segments above the number the server aims for
  * @param mergePending whether segments will be merged once writes pause
  */
final case class CollectionStats(
    vectors: Long,
    segments: Long,
    bufferedDocuments: Long,
    writeMemoryBytes: Long,
    compactionBacklog: Long,
    mergePending: Boolean
)

/** A node of a cluster, as the node that was asked sees it.
  *
  * @param ready whether it takes requests
  * @param error what is wrong, or empty
  */
final case class ClusterNode(
    id: String,
    address: String,
    up: Boolean,
    ready: Boolean,
    error: String,
    datacenter: String = "",
    rack: String = "",
    state: String = "",
    voter: Boolean = false
)

/** The state of a cluster. A single server is not `enabled` and has no nodes.
  *
  * @param nodeId the node that answered
  */
final case class Cluster(
    enabled: Boolean,
    nodeId: String,
    nodes: Seq[ClusterNode],
    epoch: Long = 0L,
    settled: Boolean = false
)

/** A search that is running.
  *
  * @param id for `AsterClient.stopQuery`
  * @param client the `name` of the client that sent it, or empty
  */
final case class RunningQuery(
    id: String,
    client: String,
    collection: String,
    operation: String,
    running: FiniteDuration
)

/** Totals of a server. The operations are counted since it started. */
final case class Usage(
    collections: Long,
    vectors: Long,
    upserts: Long,
    deletes: Long,
    searches: Long,
    gets: Long
)
