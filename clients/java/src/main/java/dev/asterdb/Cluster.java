package dev.asterdb;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/**
 * The state of a cluster, as the node that was asked sees it.
 *
 * @param enabled false for a single server, which has no nodes
 * @param nodeId the node that answered
 * @param epoch the topology epoch, or 0 if unavailable
 * @param settled whether the voter set has settled
 */
public record Cluster(boolean enabled, String nodeId, List<Node> nodes, long epoch, boolean settled) {

  /** A cluster with no reported topology epoch. */
  public Cluster(boolean enabled, String nodeId, List<Node> nodes) {
    this(enabled, nodeId, nodes, 0, false);
  }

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
  public record Node(
      String id,
      String address,
      boolean up,
      boolean ready,
      String error,
      String datacenter,
      String rack,
      String state,
      boolean voter) {
    /** A node with no reported topology fields. */
    public Node(String id, String address, boolean up, boolean ready, String error) {
      this(id, address, up, ready, error, "", "", "", false);
    }
  }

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
                text(node, "error"),
                text(node, "datacenter"),
                text(node, "rack"),
                text(node, "state"),
                Boolean.TRUE.equals(node.get("voter"))));
      }
    }
    return new Cluster(
        Boolean.TRUE.equals(json.get("enabled")),
        text(json, "node_id"),
        nodes,
        Json.number(json, "epoch"),
        Boolean.TRUE.equals(json.get("settled")));
  }

  private static String text(Map<?, ?> json, String key) {
    return json.get(key) instanceof String s ? s : "";
  }
}
