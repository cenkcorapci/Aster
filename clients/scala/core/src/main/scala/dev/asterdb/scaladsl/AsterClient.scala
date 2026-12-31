package dev.asterdb.scaladsl

import java.math.{BigDecimal => JavaDecimal}
import java.time.{Duration => JavaDuration}
import java.util.{List => JavaList, Map => JavaMap}
import java.util.concurrent.{CompletableFuture, CompletionException}

import scala.collection.immutable.ArraySeq
import scala.concurrent.duration._
import scala.concurrent.{Future, Promise}
import scala.jdk.CollectionConverters._
import scala.jdk.OptionConverters._
import scala.util.control.NonFatal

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

  /** Creates a collection without vectors, whose documents have only columns, or
    * returns the existing one of that name unchanged (server 1.9.0 or newer).
    *
    * {{{
    * val body = ColumnSettings(ColumnType.Text).searchable
    * aster.createCollection("texts", Settings().withColumn("body", body))
    * }}}
    */
  def createCollection(name: String, settings: Settings): F[Collection[F]] =
    create(name, settings)(_ => ())

  private def create(name: String, settings: Settings)(
      describe: java.CollectionBuilder => Unit
  ): F[Collection[F]] = F.async { () =>
    ToJava.attempt {
      val builder = underlying.newCollection(name)
      describe(builder)
      ToJava.all(settings, builder)
      builder.createAsync().thenApply(new Collection[F](_))
    }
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
      val nodes = c.nodes.asScala.map { n =>
        ClusterNode(n.id, n.address, n.up, n.ready, n.error, n.datacenter, n.rack, n.state, n.voter)
      }
      Cluster(c.enabled, c.nodeId, nodes.toList, c.epoch, c.settled)
    }
  }

  /** Starts removing a node. Force skips draining the node first. */
  def removeNode(id: String, force: Boolean = false): F[Unit] =
    F.async(() => underlying.removeNodeAsync(id, force).thenApply(_ => ()))

  /** The searches that are running, the longest first (server 1.9.0 or newer). */
  def queries: F[Seq[RunningQuery]] =
    F.async(() => underlying.queriesAsync().thenApply(_.asScala.map(FromJava.running).toList))

  /** The running searches of the clients with this `name`. */
  def queriesOf(client: String): F[Seq[RunningQuery]] = F.async { () =>
    underlying.queriesAsync(client).thenApply(_.asScala.map(FromJava.running).toList)
  }

  /** Stops one of the `queries`. Whoever waits for it gets an `AsterException`
    * with status 499. Fails with status 404 if it is not running any more.
    */
  def stopQuery(id: String): F[Unit] =
    F.async(() => underlying.stopQueryAsync(id).thenApply(_ => ()))

  /** Stops all searches of the clients with this `name`. Returns how many. */
  def stopQueries(client: String): F[Long] =
    F.async(() => underlying.stopQueriesAsync(client).thenApply(_.longValue))

  /** Flushes every collection, for example before a shutdown. Returns how many. */
  def flushAll: F[Long] = F.async(() => underlying.flushAllAsync().thenApply(_.longValue))

  /** Raw Prometheus text from `/metrics`. */
  def metrics: F[String] = F.async(() => underlying.metricsAsync())

  /** A handle; performs no I/O. */
  def collection(name: String): Collection[F] = new Collection[F](underlying.collection(name))
}

private object ToJava {

  /** What cannot be sent fails like any other request. */
  def attempt[A](start: => CompletableFuture[A]): CompletableFuture[A] =
    try start
    catch {
      case NonFatal(e) =>
        CompletableFuture.failedFuture(new java.AsterException(0, e.getMessage, e))
    }

  def duration(time: FiniteDuration): JavaDuration = JavaDuration.ofNanos(time.toNanos)

  /** What `java.Values` takes. */
  def value(v: Value): AnyRef = v match {
    case Value.Null => null
    case Value.Bool(on) => Boolean.box(on)
    case Value.Number(number) => number.bigDecimal
    case Value.Text(text) => text
    case Value.Items(items) => items.map(value).asJava
    case Value.Fields(fields) => fields.map { case (name, field) => name -> value(field) }.asJava
  }

  private def columnType(t: ColumnType): java.ColumnType = t match {
    case ColumnType.Int => java.ColumnType.INT
    case ColumnType.Float => java.ColumnType.FLOAT
    case ColumnType.BigNumber => java.ColumnType.BIGNUMBER
    case ColumnType.String => java.ColumnType.STRING
    case ColumnType.Text => java.ColumnType.TEXT
    case ColumnType.Json => java.ColumnType.JSON
    case ColumnType.Sparse => java.ColumnType.SPARSE
    case ColumnType.Unknown => java.ColumnType.UNKNOWN
  }

  private def column(name: String, column: ColumnSettings, builder: java.CollectionBuilder): Unit =
    builder.column(
      name,
      columnType(column.kind),
      c =>
        column.search.foreach { text =>
          c.search()
            .tokenizer(text.tokenizer match {
              case Tokenizer.Word => java.Tokenizer.WORD
              case Tokenizer.Whitespace => java.Tokenizer.WHITESPACE
              case Tokenizer.Prefix => java.Tokenizer.PREFIX
              case Tokenizer.Unknown => java.Tokenizer.UNKNOWN
            })
            .stemmer(text.stemmer match {
              case Stemmer.Off => java.Stemmer.NONE
              case Stemmer.English => java.Stemmer.ENGLISH
              case Stemmer.Unknown => java.Stemmer.UNKNOWN
            })
            .stopwords(text.stopwords: _*)
            .lowercase(text.lowercase)
            .foldAccents(text.foldAccents)
            .turkish(text.turkish)
            .minLength(text.minLength)
            .maxLength(text.maxLength)
            .minPrefix(text.minPrefix)
            .maxPrefix(text.maxPrefix)
            .k1(text.k1)
            .b(text.b)
          if (text.englishStopwords) c.englishStopwords()
        }
    )

  private def filter(f: Filter): java.Filter = f match {
    case Filter.Both(left, right) => filter(left).and(filter(right))
    case Filter.Either(left, right) => filter(left).or(filter(right))
    case Filter.Condition(column, operator, what) =>
      (operator, what) match {
        case ("in", Value.Items(items)) => java.Filter.in(column, items.map(value).asJava)
        case ("not_in", Value.Items(items)) => java.Filter.notIn(column, items.map(value).asJava)
        case ("prefix", Value.Text(start)) => java.Filter.prefix(column, start)
        case ("contains", Value.Text(part)) => java.Filter.contains(column, part)
        case ("eq", _) => java.Filter.eq(column, value(what))
        case ("ne", _) => java.Filter.ne(column, value(what))
        case ("lt", _) => java.Filter.lt(column, value(what))
        case ("lte", _) => java.Filter.lte(column, value(what))
        case ("gt", _) => java.Filter.gt(column, value(what))
        case ("gte", _) => java.Filter.gte(column, value(what))
        case _ => throw new IllegalArgumentException(s"unknown condition $operator")
      }
  }

  private def aggregate(a: Aggregate): java.Aggregate = a match {
    case Aggregate.Count => java.Aggregate.count()
    case Aggregate.CountOf(column) => java.Aggregate.count(column)
    case Aggregate.Min(column) => java.Aggregate.min(column)
    case Aggregate.Max(column) => java.Aggregate.max(column)
    case Aggregate.Sum(column) => java.Aggregate.sum(column)
    case Aggregate.Avg(column) => java.Aggregate.avg(column)
  }

  private def search(m: Match, query: java.Query): Unit = {
    val options: java.MatchBuilder => Unit = { builder =>
      builder.weight(m.weight)
      if (m.all) builder.all()
    }
    (m.what, m.what.asSparse) match {
      case (Value.Text(text), _) => query.`match`(m.column, text, options(_))
      case (_, Some(weights)) =>
        val sparse = java.SparseVector.of(weights.keys.toArray, weights.values.toArray)
        query.`match`(m.column, sparse, options(_))
      case _ =>
        throw new IllegalArgumentException(s"match of ${m.column} needs a text or Value.sparse")
    }
    ()
  }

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
    case Encoding.Int10 => java.Encoding.INT10
    case Encoding.Int8 => java.Encoding.INT8
    case Encoding.Binary => java.Encoding.BINARY
    case Encoding.Bits => java.Encoding.BITS
    case Encoding.Unknown => java.Encoding.UNKNOWN
  }

  def consistency(c: Consistency): java.Consistency = c match {
    case Consistency.One => java.Consistency.ONE
    case Consistency.Quorum => java.Consistency.QUORUM
    case Consistency.All => java.Consistency.ALL
    case Consistency.LocalOne => java.Consistency.LOCAL_ONE
    case Consistency.LocalQuorum => java.Consistency.LOCAL_QUORUM
    case Consistency.EachQuorum => java.Consistency.EACH_QUORUM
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
    settings.ttl.foreach(time => builder.ttl(duration(time)))
    settings.virtualNodes.foreach(builder.virtualNodes(_))
    settings.replicationFactor.foreach(builder.replicationFactor(_))
    settings.writeConsistency.foreach(c => builder.writeConsistency(consistency(c)))
    settings.readConsistency.foreach(c => builder.readConsistency(consistency(c)))
    settings.datacenters.foreach(copies => builder.datacenters(copies.view.mapValues(Int.box).toMap.asJava))
  }

  def all(settings: Settings, builder: java.CollectionBuilder): Unit = {
    settings.index.foreach(i => builder.index(index(i)))
    settings.encoding.foreach(e => builder.encoding(encoding(e)))
    settings.hnswM.foreach(builder.hnswM(_))
    settings.hnswEfConstruction.foreach(builder.hnswEfConstruction(_))
    settings.ivfLists.foreach(builder.ivfLists(_))
    settings.columns.foreach { case (name, chosen) => column(name, chosen, builder) }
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
      vectors(d.vectors),
      java.Values.of(d.columns.map { case (name, v) => name -> value(v) }.asJava),
      d.ttl.map(duration).orNull,
      null
    )

  def query(q: Query, collection: java.Collection): java.Query = {
    val query = q.like match {
      case Some(id) => collection.like(id)
      case None if q.vectors.isEmpty && (q.vector.nonEmpty || q.matches.isEmpty) =>
        collection.query(q.vector.toArray: _*)
      case None => collection.query(vectors(q.vectors))
    }
    query.topK(q.topK).tags(q.tags.asJava).fields(q.fields: _*)
    q.efSearch.foreach(query.efSearch(_))
    if (q.fastTags) query.fastTags()
    q.probes.foreach(query.probes(_))
    q.offset.foreach(query.offset(_))
    q.minScore.foreach(query.minScore(_))
    q.fusion.foreach(f => query.fusion(fusion(f)))
    q.weights.foreach { case (name, weight) => query.weight(name, weight) }
    q.weight.foreach(query.weight(_))
    q.matches.foreach(search(_, query))
    if (q.select.nonEmpty) query.select(q.select: _*)
    q.candidates.foreach(query.candidates(_))
    q.where.foreach(f => query.where(filter(f)))
    query.sort(q.sort: _*)
    q.groupBy.foreach(query.groupBy(_, q.groupSize))
    q.aggregates.foreach { case (name, how) => query.aggregate(name, aggregate(how)) }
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
    case java.Encoding.INT10 => Encoding.Int10
    case java.Encoding.INT8 => Encoding.Int8
    case java.Encoding.BINARY => Encoding.Binary
    case java.Encoding.BITS => Encoding.Bits
    case java.Encoding.UNKNOWN => Encoding.Unknown
  }

  private def consistency(c: java.Consistency): Option[Consistency] = c match {
    case java.Consistency.ONE => Some(Consistency.One)
    case java.Consistency.QUORUM => Some(Consistency.Quorum)
    case java.Consistency.ALL => Some(Consistency.All)
    case java.Consistency.LOCAL_ONE => Some(Consistency.LocalOne)
    case java.Consistency.LOCAL_QUORUM => Some(Consistency.LocalQuorum)
    case java.Consistency.EACH_QUORUM => Some(Consistency.EachQuorum)
    case java.Consistency.UNKNOWN => None
  }

  private def value(json: Any): Value = json match {
    case null => Value.Null
    case on: Boolean => Value.Bool(on)
    case text: String => Value.Text(text)
    case number: JavaDecimal => Value.Number(BigDecimal.exact(number))
    case number: Number => Value.Number(BigDecimal.exact(number.toString))
    case items: JavaList[_] => Value.Items(items.asScala.map(value).toList)
    case fields: JavaMap[_, _] =>
      Value.Fields(fields.asScala.map { case (name, field) => name.toString -> value(field) }.toMap)
    case other => Value.Text(other.toString)
  }

  private def values(v: java.Values): Map[String, Value] =
    v.asMap.asScala.map { case (name, json) => name -> value(json) }.toMap

  private def column(c: java.ColumnInfo): ColumnSettings = {
    val kind = c.`type` match {
      case java.ColumnType.INT => ColumnType.Int
      case java.ColumnType.FLOAT => ColumnType.Float
      case java.ColumnType.BIGNUMBER => ColumnType.BigNumber
      case java.ColumnType.STRING => ColumnType.String
      case java.ColumnType.TEXT => ColumnType.Text
      case java.ColumnType.JSON => ColumnType.Json
      case java.ColumnType.SPARSE => ColumnType.Sparse
      case java.ColumnType.UNKNOWN => ColumnType.Unknown
    }
    val default = TextSearch()
    val builtIn = "_english_"
    val words = c.stopwords.asScala.toList
    val search = TextSearch(
      c.tokenizer match {
        case java.Tokenizer.WORD => Tokenizer.Word
        case java.Tokenizer.WHITESPACE => Tokenizer.Whitespace
        case java.Tokenizer.PREFIX => Tokenizer.Prefix
        case java.Tokenizer.UNKNOWN => Tokenizer.Unknown
      },
      c.stemmer match {
        case java.Stemmer.NONE => Stemmer.Off
        case java.Stemmer.ENGLISH => Stemmer.English
        case java.Stemmer.UNKNOWN => Stemmer.Unknown
      },
      words.contains(builtIn),
      words.filter(_ != builtIn),
      c.lowercase,
      c.foldAccents,
      c.turkish,
      c.minLength,
      c.maxLength,
      // Only reported for the tokenizer that has them.
      positive(c.minPrefix).getOrElse(default.minPrefix),
      positive(c.maxPrefix).getOrElse(default.maxPrefix),
      c.k1,
      c.b
    )
    ColumnSettings(kind, if (c.search) Some(search) else None)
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
        readConsistency = consistency(i.readConsistency),
        datacenters = Option.when(!i.datacenters.isEmpty)(i.datacenters.asScala.view.mapValues(_.intValue).toMap)
      ),
      index(i.index),
      encoding(i.encoding),
      i.vectors.asScala.map { case (name, v) => name -> vector(v) }.toMap,
      i.replicas.asScala.toList,
      i.moving,
      i.columns.asScala.map { case (name, c) => name -> column(c) }.toMap,
      Some(i.ttl.getSeconds).filter(_ > 0).map(_.seconds),
      i.virtualNodes,
      Option.when(i.resizingTo > 0)(i.resizingTo)
    )
  }

  def document(d: java.Document): Document =
    Document(
      d.id,
      ArraySeq.unsafeWrapArray(d.vector),
      d.tags.asScala.toList,
      d.metadata,
      Option(d.timestamp).map(_.longValue),
      d.vectors.asScala.map { case (name, v) => name -> ArraySeq.unsafeWrapArray(v) }.toMap,
      values(d.columns),
      expiresAt = Option(d.expiresAt)
    )

  def hit(h: java.Hit): Hit =
    Hit(
      h.id,
      h.score,
      h.scores.asScala.map { case (name, s) => name -> s.doubleValue }.toMap,
      values(h.columns)
    )

  def group(g: java.Group): Group =
    Group(Option(g.value).map(value), g.hits.asScala.map(hit).toList, g.count, values(g.aggregates))

  def running(q: java.RunningQuery): RunningQuery =
    RunningQuery(q.id, q.client, q.collection, q.operation, q.running.toMillis.millis)
}

object AsterClient {

  /** A client whose operations return `Future`s. Performs no I/O.
    *
    * @param name who is asking, such as the name of your service, to recognise
    *   its searches in `queries`. ASCII only
    */
  def apply(
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): AsterClient[Future] = in[Future](url, apiKey, timeout, name)

  /** A client for any effect that has an [[Effect]]. Performs no I/O. */
  def in[F[_]: Effect](
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): AsterClient[F] = of[F](Seq(url), apiKey, timeout, name)

  /** Several addresses of a cluster. The first is used, and the rest are tried
    * in order if a connection fails. Performs no I/O.
    */
  def of[F[_]: Effect](
      urls: Seq[String],
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): AsterClient[F] = {
    val builder =
      java.AsterClient.builder().urls(urls: _*).timeout(JavaDuration.ofMillis(timeout.toMillis))
    apiKey.foreach(builder.apiKey(_))
    name.foreach(builder.name(_))
    new AsterClient[F](builder.build())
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
    F.async { () =>
      ToJava.attempt(underlying.upsertAsync(ToJava.document(document)).thenApply(_ => ()))
    }

  /** Writes many documents in one request (server 1.2.0 or newer). Limited to
    * 16 MiB and 10,000 documents with distinct ids.
    */
  def upsertAll(documents: Iterable[Document]): F[Unit] = F.async { () =>
    ToJava.attempt {
      underlying.upsertBatchAsync(documents.map(ToJava.document).toSeq.asJava).thenApply(_ => ())
    }
  }

  /** The document, or None if there is none. */
  def get(id: String): F[Option[Document]] =
    F.async(() => underlying.getAsync(id).thenApply(_.toScala.map(FromJava.document)))

  /** Removes a document. */
  def delete(id: String): F[Unit] =
    F.async(() => underlying.deleteAsync(id).thenApply(_ => ()))

  /** The nearest documents, best first. */
  def search(query: Query): F[Seq[Hit]] = F.async { () =>
    ToJava.attempt {
      ToJava.query(query, underlying).runAsync().thenApply(_.asScala.map(FromJava.hit).toList)
    }
  }

  /** The groups of a query with `groupedBy`, with their hits (server 1.9.0 or
    * newer). With only `computing`, it is one group with all hits.
    */
  def searchGroups(query: Query): F[Seq[Group]] = F.async { () =>
    ToJava.attempt {
      ToJava
        .query(query, underlying)
        .runGroupsAsync()
        .thenApply(_.asScala.map(FromJava.group).toList)
    }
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
    *
    * Settings that are fixed when a collection is created, such as columns and
    * replication, fail with status 0.
    */
  def configure(changes: Settings): F[CollectionInfo] = F.async { () =>
    import changes._
    val fixed = Seq(
      "index" -> index,
      "encoding" -> encoding,
      "hnswM" -> hnswM,
      "hnswEfConstruction" -> hnswEfConstruction,
      "ivfLists" -> ivfLists,
      "columns" -> columns.headOption
    ).collect { case (name, Some(_)) => name }
    if (fixed.isEmpty) ToJava.attempt {
      val configuration = underlying.configure()
      ToJava.changeable(changes, configuration)
      configuration.applyAsync().thenApply(FromJava.info(_))
    }
    else {
      val message = s"fixed when a collection is created: ${fixed.mkString(", ")}"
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
