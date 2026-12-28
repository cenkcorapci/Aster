package dev.asterdb;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * The little JSON this client needs. Objects are read as maps, arrays as lists, and numbers as
 * {@link Literal}s, which keep the original text.
 */
final class Json {
  private final String text;
  private int at;

  private Json(String text) {
    this.text = text;
  }

  // ---- Writing

  static void write(StringBuilder out, String s) {
    out.append('"');
    for (int i = 0; i < s.length(); i++) {
      char c = s.charAt(i);
      if (c == '"' || c == '\\') {
        out.append('\\').append(c);
      } else if (c < ' ') {
        out.append(String.format("\\u%04x", (int) c));
      } else {
        out.append(c);
      }
    }
    out.append('"');
  }

  static void write(StringBuilder out, List<String> items) {
    out.append('[');
    for (int i = 0; i < items.size(); i++) {
      if (i > 0) {
        out.append(',');
      }
      write(out, items.get(i));
    }
    out.append(']');
  }

  static void write(StringBuilder out, float[] vector) {
    out.append('[');
    for (int i = 0; i < vector.length; i++) {
      if (!Float.isFinite(vector[i])) {
        throw new IllegalArgumentException("vector contains " + vector[i]);
      }
      if (i > 0) {
        out.append(',');
      }
      out.append(vector[i]);
    }
    out.append(']');
  }

  static void write(StringBuilder out, Document d) {
    out.append("{\"id\":");
    write(out, d.id());
    out.append(",\"vector\":");
    write(out, d.vector());
    out.append(",\"tags\":");
    write(out, d.tags());
    if (d.timestamp() != null) {
      out.append(",\"timestamp\":").append(d.timestamp());
    }
    out.append(",\"metadata\":");
    write(out, d.metadata());
    out.append('}');
  }

  // ---- Reading

  /** A number as it was written; toString() returns that text. */
  private record Literal(String text) {
    @Override
    public String toString() {
      return text;
    }
  }

  /** An integer member, or 0 if there is none. */
  static long number(Map<?, ?> object, String key) {
    return object.get(key) instanceof Literal number ? Long.parseLong(number.text) : 0;
  }

  static Object parse(String text) {
    Json json = new Json(text);
    Object value = json.value(0);
    json.space();
    if (json.at != text.length()) {
      throw json.bad();
    }
    return value;
  }

  private IllegalArgumentException bad() {
    return new IllegalArgumentException("invalid JSON at " + at);
  }

  private void space() {
    while (at < text.length() && " \t\r\n".indexOf(text.charAt(at)) >= 0) {
      at++;
    }
  }

  private boolean eat(String token) {
    space();
    if (!text.startsWith(token, at)) {
      return false;
    }
    at += token.length();
    return true;
  }

  private void need(boolean condition) {
    if (!condition) {
      throw bad();
    }
  }

  private Object value(int depth) {
    need(depth <= 64);
    if (eat("{")) {
      Map<String, Object> object = new LinkedHashMap<>();
      while (!eat("}")) {
        need(object.isEmpty() || eat(","));
        need(eat("\""));
        String key = string();
        need(eat(":"));
        object.put(key, value(depth + 1));
      }
      return object;
    }
    if (eat("[")) {
      List<Object> array = new ArrayList<>();
      while (!eat("]")) {
        need(array.isEmpty() || eat(","));
        array.add(value(depth + 1));
      }
      return array;
    }
    if (eat("\"")) {
      return string();
    }
    if (eat("true")) {
      return true;
    }
    if (eat("false")) {
      return false;
    }
    if (eat("null")) {
      return null;
    }
    int start = at;
    while (at < text.length() && "0123456789+-.eE".indexOf(text.charAt(at)) >= 0) {
      at++;
    }
    need(at > start);
    return new Literal(text.substring(start, at));
  }

  /** The rest of a string whose opening quote was read. */
  private String string() {
    StringBuilder out = new StringBuilder();
    while (true) {
      need(at < text.length());
      char c = text.charAt(at++);
      if (c == '"') {
        return out.toString();
      }
      if (c != '\\') {
        out.append(c);
        continue;
      }
      need(at < text.length());
      char escape = text.charAt(at++);
      int simple = "ntrbf\"\\/".indexOf(escape);
      if (simple >= 0) {
        out.append("\n\t\r\b\f\"\\/".charAt(simple));
        continue;
      }
      need(escape == 'u' && at + 4 <= text.length());
      int code = 0;
      for (int end = at + 4; at < end; at++) {
        int digit = Character.digit(text.charAt(at), 16);
        need(digit >= 0);
        code = code * 16 + digit;
      }
      out.append((char) code);
    }
  }
}
