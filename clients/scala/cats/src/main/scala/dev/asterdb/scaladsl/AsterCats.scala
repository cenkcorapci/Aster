package dev.asterdb.scaladsl

import java.util.concurrent.CompletableFuture

import scala.concurrent.duration._

import cats.effect.Async

/** Aster for cats-effect.
  *
  * {{{
  * import cats.effect.IO
  * import dev.asterdb.scaladsl._
  *
  * val aster = AsterCats[IO]("http://127.0.0.1:8080")
  *
  * for {
  *   products <- aster.createCollection("products", 3)
  *   _        <- products.upsert(Document("sku-1", Seq(0.1f, 0.2f, 0.3f)))
  *   hits     <- products.search(Query(Seq(0.1f, 0.2f, 0.3f)).top(5))
  * } yield hits
  * }}}
  */
object AsterCats {

  /** Performs no I/O. */
  def apply[F[_]: Async](
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): AsterClient[F] = AsterClient.in[F](url, apiKey, timeout, name)(effect[F])

  /** Several addresses of a cluster. The first is used, and the rest are tried
    * in order if a connection fails.
    */
  def of[F[_]: Async](
      urls: Seq[String],
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): AsterClient[F] = AsterClient.of[F](urls, apiKey, timeout, name)(effect[F])

  private def effect[F[_]](implicit F: Async[F]): Effect[F] = new Effect[F] {
    def async[A](start: () => CompletableFuture[A]): F[A] =
      F.fromCompletableFuture(F.delay(start()))
  }
}
