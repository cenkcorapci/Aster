package dev.asterdb;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;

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

  @Test
  void rejectsNaN() {
    assertThrows(
        IllegalArgumentException.class,
        () -> Json.write(new StringBuilder(), new float[] {Float.NaN}));
  }
}
