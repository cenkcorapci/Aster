package dev.asterdb;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;

import java.math.BigDecimal;
import java.math.BigInteger;
import java.time.Duration;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import org.junit.jupiter.api.Test;

class JsonTest {
  @Test
  void stringsSurvive() {
    String s = "say \"hi\"\\\n\u0001ü😀";
    StringBuilder out = new StringBuilder();
    Json.write(out, s);
    assertEquals(s, Json.parse(out.toString()));
    assertEquals("😀ü/", Json.parse("\"\\ud83d\\ude00\\u00fc\\/\""));
  }

  @Test
  void readsObjectsAndRejectsGarbage() {
    Map<?, ?> json = (Map<?, ?>) Json.parse(" { \"a\" : [ 1.5e1 , {\"b\":null}, true ] , \"t\": 1700000000000001 } ");
    assertEquals("1700000000000001", json.get("t").toString());
    assertEquals(3, ((List<?>) json.get("a")).size());
    for (String bad : List.of("", "{", "[1 2]", "[1,", "{\"a\"}", "tru", "\"\\u12", "1 2", "[".repeat(100_000))) {
      assertThrows(IllegalArgumentException.class, () -> Json.parse(bad), bad);
    }
  }

  private static String write(Object value) {
    StringBuilder out = new StringBuilder();
    Json.write(out, value);
    return out.toString();
  }

  private static Object read(String json) {
    return Values.plain(Json.parse(json));
  }

  @Test
  void numbersAreExact() {
    assertEquals(9007199254740993L, read("9007199254740993"));
    assertEquals(Long.MIN_VALUE, read("-9223372036854775808"));
    assertEquals(new BigInteger("9223372036854775808"), read("9223372036854775808"));
    assertEquals(9.5, read("9.5"));
    assertEquals(1e30, read("1e+30"));
    assertEquals(-0.0, read("-0"));
    assertEquals(
        new BigDecimal("0.12345678901234567890123"), read("0.12345678901234567890123"));
    assertEquals(new BigDecimal("1E+400"), read("1e400"));
    for (String number : List.of("9007199254740993", "0.12345678901234567890123", "0.1", "-7")) {
      assertEquals(number, write(read(number)));
    }
    assertEquals("0.10", write(new BigDecimal("0.10")));
    assertEquals("12300", write(new BigDecimal("1.23E+4")));
    assertEquals("0.1", write(Values.plain(0.1f)));
  }

  @Test
  void anyJsonSurvives() {
    Map<String, Object> value = new HashMap<>();
    value.put("say \"hi\"\n😀", Arrays.asList(1, null, true, Map.of(7, "x"), new int[] {1, 2}));
    value.put("none", null);
    value.put("empty", List.of(Map.of(), List.of(), ""));
    assertEquals(Values.plain(value), read(write(Values.plain(value))));
    // As deep as the server allows, in an answer.
    String deep = "[".repeat(64) + "]".repeat(64);
    assertEquals(deep, write(read("{\"hits\":[{\"columns\":{\"j\":" + deep + "}}]}"))
        .replaceAll("[^\\[\\]]", "").substring(1, 129));
    assertThrows(IllegalArgumentException.class, () -> Values.plain(new Object()));
    assertThrows(IllegalArgumentException.class, () -> Values.plain(List.of(Double.NaN)));
    assertThrows(IllegalArgumentException.class, () -> write(new Object()));
  }

  @Test
  void typedValues() {
    Values values = Values.read(Json.parse("{\"f\":20,\"n\":\"0.10\",\"x\":null,\"s\":\"a\"}"));
    assertEquals(20.0, values.getDouble("f"));
    assertEquals(20L, values.getLong("f"));
    assertEquals(new BigDecimal("0.10"), values.getDecimal("n"));
    assertEquals("0.10", values.getString("n"));
    assertEquals(null, values.getLong("x"));
    assertEquals(null, values.getSparse("none"));
    assertEquals(3, values.asMap().size());
    assertEquals(Values.of(Map.of("f", 20.0f, "n", "0.10", "s", "a")), values);
    assertThrows(NumberFormatException.class, () -> values.getDouble("s"));
    assertThrows(IllegalArgumentException.class, () -> values.getSparse("s"));
  }

  @Test
  void sparseVectors() {
    SparseVector vector = SparseVector.of(new long[] {4294967295L, 3}, new float[] {0.1f, 2});
    assertEquals("{\"i\":1}", write(Map.of("i", 1)));
    assertEquals(vector, SparseVector.of(Map.of(3, 2, 4294967295L, 0.1)));
    Values read = Values.read(Json.parse("{\"v\":" + write(vector) + "}"));
    assertEquals(vector, read.getSparse("v"));
    assertEquals(Values.of(Map.of("v", vector)), read);
    assertEquals(Values.of(Map.of("v", vector)).hashCode(), read.hashCode());
    assertThrows(IllegalArgumentException.class, () -> SparseVector.of(Map.of(-1, 1)));
    assertThrows(
        IllegalArgumentException.class, () -> SparseVector.of(new long[1], new float[0]));
  }

  @Test
  void filters() {
    assertEquals("{\"a\":null}", write(Filter.isNull("a").json()));
    assertEquals("{\"a\":{\"ne\":null}}", write(Filter.notNull("a").json()));
    assertEquals(
        "{\"p\":{\"gte\":10,\"lt\":60},\"b\":{\"in\":[\"x\",\"y\"]}}",
        write(
            Filter.gte("p", 10).and(Filter.lt("p", 60)).and(Filter.in("b", "x", "y")).json()));
    Filter either = Filter.eq("a", 1).or(Filter.eq("b", 2));
    assertEquals(
        "[{\"a\":{\"eq\":1},\"c\":{\"gt\":3}},{\"b\":{\"eq\":2},\"c\":{\"gt\":3}}]",
        write(either.and(Filter.gt("c", 3)).json()));
    assertThrows(
        IllegalArgumentException.class, () -> Filter.ne("a", 1).and(Filter.ne("a", 2)));
  }

  @Test
  void secondsAreRoundedUp() {
    assertEquals(0, Json.seconds(Duration.ZERO));
    assertEquals(1, Json.seconds(Duration.ofNanos(1)));
    assertEquals(2, Json.seconds(Duration.ofMillis(1001)));
    assertEquals(Long.MAX_VALUE, Json.seconds(Duration.ofSeconds(Long.MAX_VALUE, 1)));
    assertThrows(IllegalArgumentException.class, () -> Json.seconds(Duration.ofMillis(-1)));
  }

  @Test
  void rejectsNaN() {
    assertThrows(
        IllegalArgumentException.class,
        () -> Json.write(new StringBuilder(), new float[] {Float.NaN}));
  }
}
