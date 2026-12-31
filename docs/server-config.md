# Server configuration

`aster` supports an optional `--config PATH` flag for both:

- `serve`
- `serve-rpc`

This file holds the settings of the whole server, read at startup. Settings of one
collection, such as its limits, are changed while the server runs, with a
[client library](tutorials/client-libraries.md#configuration-and-management) or the
[HTTP API](tutorials/http-api.md#change-a-collection).

When `--config` is provided, TOML fields override defaults and are used to
configure the catalog (WAL sync + compaction knobs) and the server bind
address.

## File format

TOML is parsed as a strict subset:

- Supported tables: `[server]`, `[catalog]`, `[cluster]`
- Supported keys:
  - `[server]`
    - `host` (string)
    - `port` (integer, 0..65535)
  - `[catalog]`
    - `data_dir` (string, required for durable mode)
    - `wal_sync` (string: `"always"`, `"every_ms"`, `"never"`)
    - `memtable_flush_bytes` (integer, > 0): a collection writes its newest rows to a
      segment once they take this much memory, or a sixteenth of what the process may use
    - `compaction_tier_threshold` (integer, > 0)
    - `max_segments_before_compact` (integer, > 0)
    - `idle_compaction_ms` (integer, default 5000; 0 disables): once no write
      arrived for this long, flush 2,048 or more rows that have no index yet, and merge
      leftover segments
  - `[cluster]`: `node_id`, `address`, `seeds`, `datacenter`, `rack`, `voters`,
    `host`, `replication_factor`,
    `write_consistency`, `read_consistency`, `request_timeout_ms` and
    `repair_interval_seconds`, explained in [cluster](cluster.md#configuration)
- The `seeds` array can go over several lines

What each `wal_sync` value protects against: [durability](consistency.md#durability).

Unknown tables/keys or malformed TOML produce a line-numbered error like:
`path/to/config.toml:12: unknown key '...' in section [server]`.

One server uses a data directory at a time: it holds a lock on `CATALOG.lock`, and a
second `serve` or `serve-rpc` on the same directory stops with an error.

## Stopping

`SIGTERM` and `SIGINT` stop the server after the requests in progress. Acknowledged writes
are in the write-ahead log, so nothing has to be flushed first. A second signal ends the
process at once.

## Security

- `serve` checks the key in `ASTER_API_KEY` or `--api-key`. Prefer the variable: arguments
  show in process lists. Without a key, anyone who can reach the address can read and
  change everything; the server warns when it then listens on more than the local host.
- `serve` has no TLS. Use a proxy.
- `serve-rpc` has no key. `--tls --tls-cert CERT --tls-key KEY` encrypts, but still takes
  unencrypted clients. With `--tls-ca CA` as well, clients need a certificate signed by
  that CA, and unencrypted ones are refused. `--tls-insecure` turns that check off again.
- In a [cluster](cluster.md) the key in `ASTER_CLUSTER_KEY` or `--cluster-key` is required,
  also for `serve-rpc`. The nodes check that key of each other. It is not the API key.
  What they send each other is not encrypted.

## Precedence rules

For each knob, precedence is:

1) explicit CLI flags (e.g. `--host`, `--port`, `--data-dir`)
2) `--config` TOML
3) environment defaults (`ASTER_DATA_DIR`, etc.). `ASTER_NODE_ID`, `ASTER_CLUSTER_ADDRESS`,
   `ASTER_CLUSTER_SEEDS`, `ASTER_CLUSTER_KEY`, `ASTER_DATACENTER` and `ASTER_RACK` take
   precedence over the file
4) built-in defaults: host `127.0.0.1`; port 8080 for `serve`, 9090 for `serve-rpc`;
   `wal_sync` is `every_ms`

## Example

```toml
[server]
host = "127.0.0.1"
port = 9090

[catalog]
data_dir = "/data"
wal_sync = "every_ms"
memtable_flush_bytes = 67108864
compaction_tier_threshold = 4
max_segments_before_compact = 8
idle_compaction_ms = 5000
```

