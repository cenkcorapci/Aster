package dev.asterdb.scaladsl

/** How vectors are compared. A higher score is better for all of them. */
sealed trait Metric extends Product with Serializable
object Metric {
  case object Cosine extends Metric
  case object L2 extends Metric
  case object Dot extends Metric
}

/** A stored vector. The newest timestamp (microseconds) wins; None means now.
  *
  * {{{
  * Document("sku-1", Seq(0.1f, 0.2f, 0.3f)).tagged("sale").describedAs("Lamp")
  * }}}
  */
final case class Document(
    id: String,
    vector: Seq[Float],
    tags: Seq[String] = Nil,
    metadata: String = "",
    timestamp: Option[Long] = None
) {

  /** A copy with more tags. */
  def tagged(more: String*): Document = copy(tags = tags ++ more)

  /** A copy with this free text as metadata. */
  def describedAs(text: String): Document = copy(metadata = text)

  /** A copy written at this time, in microseconds. */
  def writtenAt(microseconds: Long): Document = copy(timestamp = Some(microseconds))
}

/** A search. A plain value: keep it, refine it, run it on any collection.
  *
  * {{{
  * Query(Seq(0.1f, 0.2f, 0.3f)).top(5).tagged("sale")
  * }}}
  */
final case class Query(
    vector: Seq[Float],
    topK: Int = 10,
    efSearch: Option[Int] = None,
    tags: Seq[String] = Nil
) {

  /** How many documents to return. */
  def top(count: Int): Query = copy(topK = count)

  /** Higher finds more of the true neighbours and takes longer. */
  def exploring(ef: Int): Query = copy(efSearch = Some(ef))

  /** Only documents that carry all of these tags. */
  def tagged(more: String*): Query = copy(tags = tags ++ more)
}

/** A search result. A higher score is better for every metric. */
final case class Hit(id: String, score: Double)

/** Settings of a collection. None keeps the default or, in `configure`, the
  * current value. Limits default to 0, which means unlimited; requests over a
  * limit fail with status 429.
  *
  * {{{
  * Settings().withHnswM(32).withMaxVectors(1000000)
  * }}}
  */
final case class Settings(
    hnswM: Option[Int] = None,
    hnswEfConstruction: Option[Int] = None,
    hnswEfSearch: Option[Int] = None,
    maxVectors: Option[Long] = None,
    memoryBudgetBytes: Option[Long] = None,
    maxQps: Option[Long] = None,
    storageQuotaBytes: Option[Long] = None
) {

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

/** The configuration of a collection. Aster Cloud and servers before 1.6.0 do
  * not report the settings, which are then None.
  */
final case class CollectionInfo(
    name: String,
    dimension: Int,
    metric: Metric,
    settings: Settings
)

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

/** Totals of a server. The operations are counted since it started. */
final case class Usage(
    collections: Long,
    vectors: Long,
    upserts: Long,
    deletes: Long,
    searches: Long,
    gets: Long
)
