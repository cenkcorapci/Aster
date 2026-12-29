package dev.asterdb;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/**
 * The state of a cluster, as the node that was asked sees it.
 *
 * @param enabled false for a single server, which has no nodes
 * @param nodeId the node that answered
 */
public record Cluster(boolean enabled, String nodeId, List<Node> nodes) {

  /** Copies the nodes. */
  public Cluster {
    nodes = List.copyOf(nodes);
  }

  /**
   * A node.
   *
   * @param ready whether it takes requests
   * @param error what is wrong, or empty
   */
  public record Node(String id, String address, boolean up, boolean ready, String error) {}

  static Cluster of(Map<?, ?> json) {
    List<Node> nodes = new ArrayList<>();
    if (json.get("nodes") instanceof List<?> list) {
      for (Object item : list) {
        Map<?, ?> node = (Map<?, ?>) item;
        nodes.add(
            new Node(
                text(node, "id"),
                text(node, "address"),
                Boolean.TRUE.equals(node.get("up")),
                Boolean.TRUE.equals(node.get("ready")),
                text(node, "error")));
      }
    }
    return new Cluster(Boolean.TRUE.equals(json.get("enabled")), text(json, "node_id"), nodes);
  }

  private static String text(Map<?, ?> json, String key) {
    return json.get(key) instanceof String s ? s : "";
  }
}
