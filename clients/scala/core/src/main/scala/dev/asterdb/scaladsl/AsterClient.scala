package dev.asterdb.scaladsl

import java.time.{Duration => JavaDuration}
import java.util.{Map => JavaMap}
import java.util.concurrent.{CompletableFuture, CompletionException}

import scala.collection.immutable.ArraySeq
import scala.concurrent.duration._
import scala.concurrent.{Future, Promise}
import scala.jdk.CollectionConverters._
import scala.jdk.OptionConverters._

import dev.{asterdb => java}

/** How to start an asynchronous operation in `F`. Lazy effects start it each
  * time they run; a `Future` starts it at once.
  */
trait Effect[F[_]] {
  def async[A](start: () => CompletableFuture[A]): F[A]
}

object Effect {
  implicit val future: Effect[Future] = new Effect[Future] {
    def async[A](start: () => CompletableFuture[A]): Future[A] = {
      val promise = Promise[A]()
      start().whenComplete { (value, error) =>
        error match {
          case null => promise.success(value)
          case e: CompletionException if e.getCause != null => promise.failure(e.getCause)
          case e => promise.failure(e)
        }
      }
      promise.future
    }
  }
}

/** Client for the Aster vector database over the HTTP JSON API.
  *
  * {{{
  * import dev.asterdb.scaladsl._
  *
  * val aster = AsterClient("http://127.0.0.1:8080")
  *
  * for {
  *   products <- aster.createCollection("products", 3)
  *   _        <- products.upsert(Document("sku-1", Seq(0.1f, 0.2f, 0.3f)).tagged("sale"))
  *   hits     <- products.search(Query(Seq(0.1f, 0.2f, 0.3f)).top(5).tagged("sale"))
  * } yield hits
  * }}}
  *
  * This one returns `Future`s. `AsterCats` and `AsterZio`, in their own
  * modules, build the same client for cats-effect and ZIO. Failed requests fail
  * the effect with `dev.asterdb.AsterException`.
  */
final class AsterClient[F[_]] private (underlying: java.AsterClient)(implicit F: Effect[F]) {

  /** Completes when the server answers. */
  def health: F[Unit] = F.async(() => underlying.healthAsync().thenApply(_ => ()))

  /** Creates a collection, or returns the existing one of that name unchanged. */
  def createCollection(
      name: String,
      dimension: Int,
      metric: Metric = Metric.Cosine
  ): F[Collection[F]] = createCollection(name, dimension, metric, Settings())

  /** Creates a collection with settings, or returns the existing one of that
    * name unchanged.
    */
  def createCollection(
      name: String,
      dimension: Int,
      metric: Metric,
      settings: Settings
  ): F[Collection[F]] =
    create(name, settings)(_.dimension(dimension).metric(ToJava.metric(metric)))

  /** Creates a collection whose documents have named vectors, or returns the
    * existing one of that name unchanged (server 1.7.0 or newer).
    *
    * {{{
    * aster.createCollection(
    *   "shop",
    *   Map("title" -> VectorSettings(384), "image" -> VectorSettings(512, Metric.L2))
    * )
    * }}}
    */
  def createCollection(name: String, vectors: Map[String, VectorSettings]): F[Collection[F]] =
    createCollection(name, vectors, Settings())

  /** Creates a collection whose documents have named vectors, with settings, or
    * returns the existing one of that name unchanged (server 1.7.0 or newer).
    */
  def createCollection(
      name: String,
      vectors: Map[String, VectorSettings],
      settings: Settings
  ): F[Collection[F]] = create(name, settings) { builder =>
    vectors.foreach { case (vector, chosen) =>
      builder.vector(vector, chosen.dimension, ToJava.vector(chosen, _))
    }
  }

  private def create(name: String, settings: Settings)(
      describe: java.CollectionBuilder => Unit
  ): F[Collection[F]] = F.async { () =>
    val builder = underlying.newCollection(name)
    describe(builder)
    ToJava.all(settings, builder)
    builder.createAsync().thenApply(new Collection[F](_))
  }

  /** Describes every collection. */
  def listCollections: F[Seq[CollectionInfo]] =
    F.async(() => underlying.listCollectionsAsync().thenApply(_.asScala.map(FromJava.info).toList))

  /** Totals of the server. */
  def usage: F[Usage] = F.async { () =>
    underlying
      .usageAsync()
      .thenApply(u => Usage(u.collections, u.vectors, u.upserts, u.deletes, u.searches, u.gets))
  }

  /** The nodes of the cluster and their state (server 1.8.0 or newer). */
  def cluster: F[Cluster] = F.async { () =>
    underlying.clusterAsync().thenApply { c =>
      val nodes = c.nodes.asScala.map(n => ClusterNode(n.id, n.address, n.up, n.ready, n.error))
      Cluster(c.enabled, c.nodeId, nodes.toList)
    }
  }

  /** Flushes every collection, for example before a shutdown. Returns how many. */
  def flushAll: F[Long] = F.async(() => underlying.flushAllAsync().thenApply(_.longValue))

  /** A handle; performs no I/O. */
  def collection(name: String): Collection[F] = new Collection[F](underlying.collection(name))
}

private object ToJava {
  def metric(m: Metric): java.Metric = m match {
    case Metric.Cosine => java.Metric.COSINE
    case Metric.L2 => java.Metric.L2
    case Metric.Dot => java.Metric.DOT
    case Metric.L1 => java.Metric.L1
    case Metric.Hamming => java.Metric.HAMMING
    case Metric.Jaccard => java.Metric.JACCARD
    case Metric.Unknown => java.Metric.UNKNOWN
  }

  def index(i: Index): java.Index = i match {
    case Index.Hnsw => java.Index.HNSW
    case Index.Ivf => java.Index.IVF
    case Index.Flat => java.Index.FLAT
    case Index.Unknown => java.Index.UNKNOWN
  }

  def encoding(e: Encoding): java.Encoding = e match {
    case Encoding.Float32 => java.Encoding.FLOAT32
    case Encoding.Float16 => java.Encoding.FLOAT16
    case Encoding.Int8 => java.Encoding.INT8
    case Encoding.Binary => java.Encoding.BINARY
    case Encoding.Bits => java.Encoding.BITS
    case Encoding.Unknown => java.Encoding.UNKNOWN
  }

  def consistency(c: Consistency): java.Consistency = c match {
    case Consistency.One => java.Consistency.ONE
    case Consistency.Quorum => java.Consistency.QUORUM
    case Consistency.All => java.Consistency.ALL
  }

  def fusion(f: Fusion): java.Fusion = f match {
    case Fusion.Rank => java.Fusion.RANK
    case Fusion.Score => java.Fusion.SCORE
  }

  def changeable(settings: Settings, builder: java.SettingsBuilder[_]): Unit = {
    settings.hnswEfSearch.foreach(builder.hnswEfSearch(_))
    settings.ivfProbes.foreach(builder.ivfProbes(_))
    settings.maxVectors.foreach(builder.maxVectors(_))
    settings.memoryBudgetBytes.foreach(builder.memoryBudgetBytes(_))
    settings.maxQps.foreach(builder.maxQps(_))
    settings.storageQuotaBytes.foreach(builder.storageQuotaBytes(_))
    settings.replicationFactor.foreach(builder.replicationFactor(_))
    settings.writeConsistency.foreach(c => builder.writeConsistency(consistency(c)))
    settings.readConsistency.foreach(c => builder.readConsistency(consistency(c)))
  }

  def all(settings: Settings, builder: java.CollectionBuilder): Unit = {
    settings.index.foreach(i => builder.index(index(i)))
    settings.encoding.foreach(e => builder.encoding(encoding(e)))
    settings.hnswM.foreach(builder.hnswM(_))
    settings.hnswEfConstruction.foreach(builder.hnswEfConstruction(_))
    settings.ivfLists.foreach(builder.ivfLists(_))
    changeable(settings, builder)
  }

  def vector(settings: VectorSettings, builder: java.VectorBuilder): Unit = {
    builder.metric(metric(settings.metric))
    settings.index.foreach(i => builder.index(index(i)))
    settings.encoding.foreach(e => builder.encoding(encoding(e)))
    settings.hnswM.foreach(builder.hnswM(_))
    settings.hnswEfConstruction.foreach(builder.hnswEfConstruction(_))
    settings.hnswEfSearch.foreach(builder.hnswEfSearch(_))
    settings.ivfLists.foreach(builder.ivfLists(_))
    settings.ivfProbes.foreach(builder.ivfProbes(_))
  }

  def vectors(named: Map[String, Seq[Float]]): JavaMap[String, Array[Float]] =
    named.map { case (name, values) => name -> values.toArray }.asJava

  def document(d: Document): java.Document =
    new java.Document(
      d.id,
      d.vector.toArray,
      d.tags.asJava,
      d.metadata,
      d.timestamp.map(Long.box).orNull,
      vectors(d.vectors)
    )

  def query(q: Query, collection: java.Collection): java.Query = {
    val query = q.like match {
      case Some(id) => collection.like(id)
      case None if q.vectors.isEmpty => collection.query(q.vector.toArray: _*)
      case None => collection.query(vectors(q.vectors))
    }
    query.topK(q.topK).tags(q.tags.asJava).fields(q.fields: _*)
    q.efSearch.foreach(query.efSearch(_))
    q.probes.foreach(query.probes(_))
    q.offset.foreach(query.offset(_))
    q.minScore.foreach(query.minScore(_))
    q.fusion.foreach(f => query.fusion(fusion(f)))
    q.weights.foreach { case (name, weight) => query.weight(name, weight) }
    query
  }
}

private object FromJava {
  private def metric(m: java.Metric): Metric = m match {
    case java.Metric.COSINE => Metric.Cosine
    case java.Metric.L2 => Metric.L2
    case java.Metric.DOT => Metric.Dot
    case java.Metric.L1 => Metric.L1
    case java.Metric.HAMMING => Metric.Hamming
    case java.Metric.JACCARD => Metric.Jaccard
    case java.Metric.UNKNOWN => Metric.Unknown
  }

  private def index(i: java.Index): Index = i match {
    case java.Index.HNSW => Index.Hnsw
    case java.Index.IVF => Index.Ivf
    case java.Index.FLAT => Index.Flat
    case java.Index.UNKNOWN => Index.Unknown
  }

  private def encoding(e: java.Encoding): Encoding = e match {
    case java.Encoding.FLOAT32 => Encoding.Float32
    case java.Encoding.FLOAT16 => Encoding.Float16
    case java.Encoding.INT8 => Encoding.Int8
    case java.Encoding.BINARY => Encoding.Binary
    case java.Encoding.BITS => Encoding.Bits
    case java.Encoding.UNKNOWN => Encoding.Unknown
  }

  private def consistency(c: java.Consistency): Option[Consistency] = c match {
    case java.Consistency.ONE => Some(Consistency.One)
    case java.Consistency.QUORUM => Some(Consistency.Quorum)
    case java.Consistency.ALL => Some(Consistency.All)
    case java.Consistency.UNKNOWN => None
  }

  /** The settings of an index are never 0, unless they are not reported. */
  private def positive(value: Int) = Some(value).filter(_ > 0)

  private def vector(v: java.VectorInfo): VectorSettings =
    VectorSettings(
      v.dimension,
      metric(v.metric),
      Some(index(v.index)),
      Some(encoding(v.encoding)),
      positive(v.hnswM),
      positive(v.hnswEfConstruction),
      positive(v.hnswEfSearch),
      positive(v.ivfLists),
      positive(v.ivfProbes)
    )

  def info(i: java.CollectionInfo): CollectionInfo = {
    // A limit of 0 is a setting, unless the server does not report any.
    val reported = i.hnswM > 0 || !i.vectors.isEmpty
    def limit(value: Long) = if (reported) Some(value) else None
    CollectionInfo(
      i.name,
      i.dimension,
      metric(i.metric),
      Settings(
        positive(i.hnswM),
        positive(i.hnswEfConstruction),
        positive(i.hnswEfSearch),
        limit(i.maxVectors),
        limit(i.memoryBudgetBytes),
        limit(i.maxQps),
        limit(i.storageQuotaBytes),
        ivfLists = positive(i.ivfLists),
        ivfProbes = positive(i.ivfProbes),
        replicationFactor = positive(i.replicationFactor),
        writeConsistency = consistency(i.writeConsistency),
        readConsistency = consistency(i.readConsistency)
      ),
      index(i.index),
      encoding(i.encoding),
      i.vectors.asScala.map { case (name, v) => name -> vector(v) }.toMap,
      i.replicas.asScala.toList,
      i.moving
    )
  }

  def document(d: java.Document): Document =
    Document(
      d.id,
      ArraySeq.unsafeWrapArray(d.vector),
      d.tags.asScala.toList,
      d.metadata,
      Option(d.timestamp).map(_.longValue),
      d.vectors.asScala.map { case (name, v) => name -> ArraySeq.unsafeWrapArray(v) }.toMap
    )

  def hit(h: java.Hit): Hit =
    Hit(h.id, h.score, h.scores.asScala.map { case (name, s) => name -> s.doubleValue }.toMap)
}

object AsterClient {

  /** A client whose operations return `Future`s. Performs no I/O. */
  def apply(
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds
  ): AsterClient[Future] = in[Future](url, apiKey, timeout)

  /** A client for any effect that has an [[Effect]]. Performs no I/O. */
  def in[F[_]: Effect](
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds
  ): AsterClient[F] = {
    val builder =
      java.AsterClient.builder().url(url).timeout(JavaDuration.ofMillis(timeout.toMillis))
    new AsterClient[F](apiKey.fold(builder)(builder.apiKey).build())
  }
}

/** Handle to one collection. */
final class Collection[F[_]] private[scaladsl] (underlying: java.Collection)(implicit
    F: Effect[F]
) {

  /** The same collection, whose reads, writes and searches wait for this many
    * replicas, whatever it is set to (server 1.8.0 or newer).
    *
    * {{{
    * products.withConsistency(Consistency.All).get("sku-1")
    * }}}
    */
  def withConsistency(level: Consistency): Collection[F] =
    new Collection[F](underlying.withConsistency(ToJava.consistency(level)))

  /** Inserts or replaces one document. */
  def upsert(document: Document): F[Unit] =
    F.async(() => underlying.upsertAsync(ToJava.document(document)).thenApply(_ => ()))

  /** Writes many documents in one request (server 1.2.0 or newer). Limited to
    * 16 MiB and 10,000 documents with distinct ids.
    */
  def upsertAll(documents: Iterable[Document]): F[Unit] = F.async { () =>
    underlying.upsertBatchAsync(documents.map(ToJava.document).toSeq.asJava).thenApply(_ => ())
  }

  /** The document, or None if there is none. */
  def get(id: String): F[Option[Document]] =
    F.async(() => underlying.getAsync(id).thenApply(_.toScala.map(FromJava.document)))

  /** Removes a document. */
  def delete(id: String): F[Unit] =
    F.async(() => underlying.deleteAsync(id).thenApply(_ => ()))

  /** The nearest documents, best first. */
  def search(query: Query): F[Seq[Hit]] = F.async { () =>
    ToJava.query(query, underlying).runAsync().thenApply(_.asScala.map(FromJava.hit).toList)
  }

  /** The configuration. */
  def info: F[CollectionInfo] =
    F.async(() => underlying.infoAsync().thenApply(FromJava.info(_)))

  /** Changes settings of the running collection and returns the new
    * configuration (server 1.6.0 or newer).
    *
    * {{{
    * products.configure(Settings().withMaxVectors(2000000).withHnswEfSearch(128))
    * }}}
    */
  def configure(changes: Settings): F[CollectionInfo] = F.async { () =>
    import changes._
    val fixed = Seq(index, encoding, hnswM, hnswEfConstruction, ivfLists)
    if (fixed.forall(_.isEmpty)) {
      val configuration = underlying.configure()
      ToJava.changeable(changes, configuration)
      configuration.applyAsync().thenApply(FromJava.info(_))
    } else {
      val message =
        "index, encoding, hnswM, hnswEfConstruction and ivfLists are fixed when a collection is created"
      CompletableFuture.failedFuture(new java.AsterException(0, message, null))
    }
  }

  /** Live numbers. */
  def stats: F[CollectionStats] = F.async { () =>
    underlying
      .statsAsync()
      .thenApply(s =>
        CollectionStats(
          s.vectors,
          s.segments,
          s.bufferedDocuments,
          s.writeMemoryBytes,
          s.compactionBacklog,
          s.mergePending
        )
      )
  }

  /** Merges all segments and reclaims the space of deleted documents. Flush
    * first to include recent ones. Raise the client's timeout for large
    * collections; after a timeout the server still finishes the work.
    */
  def compact: F[Unit] = F.async(() => underlying.compactAsync().thenApply(_ => ()))

  /** Seals recent writes and waits for their index. */
  def flush: F[Unit] = F.async(() => underlying.flushAsync().thenApply(_ => ()))

  /** Deletes the collection and its data. */
  def drop: F[Unit] = F.async(() => underlying.dropAsync().thenApply(_ => ()))
}
