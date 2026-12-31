package dev.asterdb.scaladsl

import java.util.concurrent.CompletableFuture

import scala.concurrent.duration._

import dev.asterdb.AsterException
import zio.{IO, ULayer, ZIO, ZLayer}

/** Aster for ZIO, with `AsterException` as the error type.
  *
  * {{{
  * import dev.asterdb.scaladsl._
  * import zio._
  *
  * val program = for {
  *   aster    <- ZIO.service[AsterZio.Client]
  *   products <- aster.createCollection("products", 3)
  *   _        <- products.upsert(Document("sku-1", Seq(0.1f, 0.2f, 0.3f)))
  *   hits     <- products.search(Query(Seq(0.1f, 0.2f, 0.3f)).top(5))
  * } yield hits
  *
  * program.provide(AsterZio.layer("http://127.0.0.1:8080"))
  * }}}
  */
object AsterZio {
  type Result[A] = IO[AsterException, A]
  type Client = AsterClient[Result]

  /** Performs no I/O. */
  def apply(
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): Client = AsterClient.in[Result](url, apiKey, timeout, name)(effect)

  /** Several addresses of a cluster. The first is used, and the rest are tried
    * in order if a connection fails.
    */
  def of(
      urls: Seq[String],
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): Client = AsterClient.of[Result](urls, apiKey, timeout, name)(effect)

  def layer(
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds,
      name: Option[String] = None
  ): ULayer[Client] = ZLayer.succeed(apply(url, apiKey, timeout, name))

  private val effect: Effect[Result] = new Effect[Result] {
    def async[A](start: () => CompletableFuture[A]): Result[A] =
      ZIO.fromCompletableFuture(start()).refineToOrDie[AsterException]
  }
}
