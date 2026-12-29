package dev.asterdb.scaladsl

import java.math.{BigDecimal => JavaDecimal}

import scala.language.implicitConversions
import scala.util.Try

/** What a column holds (server 1.9.0 or newer). */
sealed trait ColumnType extends Product with Serializable
object ColumnType {

  /** A whole number of 64 bits. */
  case object Int extends ColumnType

  /** A number of 64 bits. */
  case object Float extends ColumnType

  /** An exact decimal number of up to 100 digits, for money and ids beyond 64 bits. */
  case object BigNumber extends ColumnType

  /** Up to 256 characters. */
  case object String extends ColumnType

  /** Up to 2,000 characters. */
  case object Text extends ColumnType

  /** Any JSON up to 64 KiB. */
  case object Json extends ColumnType

  /** A sparse vector, see `Value.sparse`. */
  case object Sparse extends ColumnType

  /** Only in a [[CollectionInfo]]: this client does not know the type. */
  case object Unknown extends ColumnType
}

/** What a word is, in a column with full-text search. */
sealed trait Tokenizer extends Product with Serializable
object Tokenizer {

  /** Letters and digits; every Chinese, Japanese or Korean character by itself.
    * The default.
    */
  case object Word extends Tokenizer

  /** Whatever is between spaces, for codes such as `AB-12/3`. */
  case object Whitespace extends Tokenizer

  /** Like `Word`, and a word is also found by how it begins, for search as you
    * type.
    */
  case object Prefix extends Tokenizer

  /** Only in a [[CollectionInfo]]: this client does not know the tokenizer. */
  case object Unknown extends Tokenizer
}

/** Which forms of a word are the same, in a column with full-text search. */
sealed trait Stemmer extends Product with Serializable
object Stemmer {

  /** Only the same word. The default. */
  case object Off extends Stemmer

  /** "lamps" finds "lamp". */
  case object English extends Stemmer

  /** Only in a [[CollectionInfo]]: this client does not know the stemmer. */
  case object Unknown extends Stemmer
}

/** How words are found in a column.
  *
  * {{{
  * TextSearch(stemmer = Stemmer.English, englishStopwords = true)
  * }}}
  *
  * @param englishStopwords ignores the usual English words, such as "the"
  * @param stopwords ignores these words too
  * @param lowercase whether "Lamp" is "lamp"
  * @param foldAccents whether "café" is "cafe"
  * @param turkish whether I and İ are the capitals of ı and i
  * @param minLength shorter words are ignored
  * @param maxLength longer words are ignored
  * @param minPrefix how much of a word `Tokenizer.Prefix` needs
  * @param maxPrefix how much of a word `Tokenizer.Prefix` indexes
  * @param k1 how much repeated words count
  * @param b how much long texts are held back
  */
final case class TextSearch(
    tokenizer: Tokenizer = Tokenizer.Word,
    stemmer: Stemmer = Stemmer.Off,
    englishStopwords: Boolean = false,
    stopwords: Seq[String] = Nil,
    lowercase: Boolean = true,
    foldAccents: Boolean = true,
    turkish: Boolean = false,
    minLength: Int = 1,
    maxLength: Int = 40,
    minPrefix: Int = 2,
    maxPrefix: Int = 12,
    k1: Double = 1.2,
    b: Double = 0.75
)

/** A column of a collection.
  *
  * @param search full-text search, for `String` and `Text`. None: its words
  *   cannot be searched
  */
final case class ColumnSettings(kind: ColumnType, search: Option[TextSearch] = None) {

  /** A copy whose words can be searched. */
  def searchable: ColumnSettings = searchable(TextSearch())

  /** A copy whose words can be searched like this. */
  def searchable(how: TextSearch): ColumnSettings = copy(search = Some(how))
}

/** A value of a column: what JSON has. Strings, numbers and booleans become one
  * by themselves.
  *
  * {{{
  * Document("sku-1", vector).having(
  *   "title" -> "Lamp",
  *   "price" -> 49.5,
  *   "terms" -> Value.sparse(17 -> 0.8, 4211 -> 0.3),
  *   "extra" -> Value.fields("sizes" -> Value.items(1, 2, Value.Null))
  * )
  * hit.columns("price").asDouble // Some(49.5)
  * }}}
  */
sealed trait Value extends Product with Serializable {

  /** Of a string, text or bignumber column. */
  def asString: Option[String] = this match {
    case Value.Text(text) => Some(text)
    case _ => None
  }

  /** The exact number, of any column with numbers. The server writes those of a
    * bignumber column as text.
    */
  def asDecimal: Option[BigDecimal] = this match {
    case Value.Number(number) => Some(number)
    case Value.Text(text) => Try(BigDecimal.exact(new JavaDecimal(text))).toOption
    case _ => None
  }

  /** Of an int column. None if it is not a whole number of 64 bits. */
  def asLong: Option[Long] = asDecimal.flatMap(n => Try(n.bigDecimal.longValueExact).toOption)

  /** Of a float column. */
  def asDouble: Option[Double] = asDecimal.map(_.doubleValue)

  /** In a json column. */
  def asBoolean: Option[Boolean] = this match {
    case Value.Bool(on) => Some(on)
    case _ => None
  }

  /** The weights by index, of a sparse column. */
  def asSparse: Option[Map[Long, Float]] = this match {
    case Value.Fields(Value.SparseFields(indices, weights)) =>
      val at = indices.flatMap(_.asLong)
      val values = weights.flatMap(_.asDecimal.map(_.floatValue))
      if (at.size == indices.size && values.size == at.size && weights.size == at.size)
        Some(at.zip(values).toMap)
      else None
    case _ => None
  }
}

object Value {
  case object Null extends Value
  final case class Bool(value: Boolean) extends Value

  /** Exact: 20 and 20.0 are equal, and no digits are lost. */
  final case class Number(value: BigDecimal) extends Value
  final case class Text(value: String) extends Value
  final case class Items(values: Seq[Value]) extends Value
  final case class Fields(values: Map[String, Value]) extends Value

  /** A list, for a json column. */
  def items(values: Value*): Value = Items(values.toList)

  /** An object, for a json column. */
  def fields(values: (String, Value)*): Value = Fields(values.toMap)

  /** A sparse vector: weights by index, from 0 to 4,294,967,295. */
  def sparse[I](weights: (I, Double)*)(implicit I: Integral[I]): Value = {
    val sorted = weights.map { case (index, weight) => I.toLong(index) -> weight }.sortBy(_._1)
    Fields(
      Map(
        "indices" -> Items(sorted.map { case (index, _) => fromLong(index) }.toList),
        // The server has less than a Float.
        "values" -> Items(sorted.map { case (_, weight) => fromFloat(weight.toFloat) }.toList)
      )
    )
  }

  private object SparseFields {
    def unapply(fields: Map[String, Value]): Option[(Seq[Value], Seq[Value])] =
      (fields.get("indices"), fields.get("values")) match {
        case (Some(Items(indices)), Some(Items(values))) => Some((indices, values))
        case _ => None
      }
  }

  implicit def fromString(value: String): Value = Text(value)
  implicit def fromBoolean(value: Boolean): Value = Bool(value)
  implicit def fromInt(value: Int): Value = Number(BigDecimal(value))
  implicit def fromLong(value: Long): Value = Number(BigDecimal(value))
  implicit def fromBigInt(value: BigInt): Value = Number(BigDecimal.exact(value))
  implicit def fromBigDecimal(value: BigDecimal): Value = Number(value)

  /** Fails for NaN and infinite numbers. */
  implicit def fromDouble(value: Double): Value = finite(value, value.toString)

  /** 0.1f means 0.1. Fails for NaN and infinite numbers. */
  implicit def fromFloat(value: Float): Value = finite(value.toDouble, value.toString)

  private def finite(value: Double, text: String): Value = {
    require(!value.isNaN && !value.isInfinite, s"not a finite number: $value")
    Number(BigDecimal.exact(text))
  }
}

/** Which values the columns of a document must have.
  *
  * {{{
  * Column("price") < 60 && Column("brand").in("acme", "other")
  * Column("brand") === "acme" || Column("brand").isMissing
  * }}}
  *
  * With `&&`, a column can be compared in the same way only once: use `in` or
  * `notIn` for several values.
  */
sealed trait Filter extends Product with Serializable {

  /** Both. */
  def &&(other: Filter): Filter = Filter.Both(this, other)

  /** One of them, or both. */
  def ||(other: Filter): Filter = Filter.Either(this, other)
}

object Filter {

  /** @param operator as in the HTTP API, such as `lt` */
  final case class Condition private[scaladsl] (column: String, operator: String, value: Value)
      extends Filter
  final case class Both(left: Filter, right: Filter) extends Filter
  final case class Either(left: Filter, right: Filter) extends Filter
}

/** A column to compare, for a [[Filter]]. A missing value is only found by
  * `isMissing`.
  */
final case class Column(name: String) {
  private def is(operator: String, value: Value): Filter = Filter.Condition(name, operator, value)

  def ===(value: Value): Filter = is("eq", value)
  def =!=(value: Value): Filter = is("ne", value)
  def <(value: Value): Filter = is("lt", value)
  def <=(value: Value): Filter = is("lte", value)
  def >(value: Value): Filter = is("gt", value)
  def >=(value: Value): Filter = is("gte", value)

  /** Any of these values. */
  def in(values: Value*): Filter = is("in", Value.Items(values.toList))

  /** None of these values. */
  def notIn(values: Value*): Filter = is("not_in", Value.Items(values.toList))

  /** A string or text that begins like this. */
  def startsWith(start: String): Filter = is("prefix", start)

  /** A string or text with this in it. */
  def contains(part: String): Filter = is("contains", part)

  /** No value. */
  def isMissing: Filter = is("eq", Value.Null)

  /** Any value. */
  def isPresent: Filter = is("ne", Value.Null)
}

/** A search in a column.
  *
  * {{{
  * Match("title", "desk lamp")
  * Match("terms", Value.sparse(17 -> 1.2), weight = 2)
  * }}}
  *
  * @param what the words to search for, or a `Value.sparse`
  * @param weight how much it counts when there are several searches in one
  * @param all only documents with every word, instead of any
  */
final case class Match(column: String, what: Value, weight: Double = 1, all: Boolean = false)

/** A number to work out for every group. It is about the candidates of the
  * search, not the whole collection.
  */
sealed trait Aggregate extends Product with Serializable
object Aggregate {

  /** How many documents. */
  case object Count extends Aggregate

  /** How many documents with a value in this column. */
  final case class CountOf(column: String) extends Aggregate
  final case class Min(column: String) extends Aggregate
  final case class Max(column: String) extends Aggregate
  final case class Sum(column: String) extends Aggregate
  final case class Avg(column: String) extends Aggregate
}

/** Documents with the same value of the column in `groupedBy`.
  *
  * @param value of that column; None for documents without one, and without
  *   `groupedBy`
  * @param hits the best of them
  * @param count how many of the candidates were in it, those not among the hits
  *   too
  * @param aggregates what `computing` asked for, of all of them. Those without a
  *   result are left out
  */
final case class Group(
    value: Option[Value],
    hits: Seq[Hit],
    count: Long,
    aggregates: Map[String, Value]
)
