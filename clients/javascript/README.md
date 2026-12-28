# @aster-db/client

Client for the [Aster](https://github.com/cenkcorapci/Aster) vector database over the HTTP JSON API of
`aster serve`. Uses the built-in `fetch`; Node 18 or newer, no dependencies.

```bash
npm install @aster-db/client
```

```ts
import { AsterClient } from "@aster-db/client";

const client = new AsterClient({ url: "http://127.0.0.1:8080" });
const products = await client.createCollection("products", { dimension: 384 });

await products.upsert({ id: "doc-1", vector, tags: ["electronics"] });
await products.upsertBatch(documents);
const hits = await products.search(query, { topK: 10, efSearch: 128 });
```

Batch writes need server 1.2.0 or newer. License: AGPL-3.0-or-later.
