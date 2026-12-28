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
