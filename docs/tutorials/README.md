# Tutorials

Practical guides. The embedded
engine API (`aster::Db`) is the stable in-process contract — see
[database management](database-management.md) and [versioning](../versioning.md).

| Tutorial | Audience |
| --- | --- |
| [Database management](database-management.md) | Embed or run the C++ engine: open, upsert, search, flush, compact, Docker |
| [HTTP API](http-api.md) | Multi-collection JSON server (`aster serve`) |
| [Client libraries](client-libraries.md) | Use `aster serve` from Python, JavaScript, Rust, Go, Java, Kotlin, Scala or C++ |

Complete programs, such as document search with a language model or a LangChain
store, are in [`tutorials/`](../../tutorials/README.md).

Typed values, full-text and sparse search, expiry: [columns](../columns.md).
What reads, writes and crashes guarantee: [consistency](../consistency.md).
Several servers with copies of each other's data: [clusters](../cluster.md).

For architecture and roadmap, see [design](../design.md),
[vector encodings](../vector-encoding.md), and the
[development plan](../development-plan.md).
