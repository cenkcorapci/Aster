# @asterdb/client

JavaScript / TypeScript client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies.

```bash
npm install @asterdb/client
```

```ts
import { connect, document, metadata, tagged, topK } from "@asterdb/client";

const aster = connect("http://127.0.0.1:8080");
const products = await aster.createCollection("products", 3, "cosine");

await products.upsert(document("sku-1", [0.1, 0.2, 0.3], tagged("sale"), metadata("Lamp")));

const hits = await products.search([0.1, 0.2, 0.3], topK(5), tagged("sale"));
hits.forEach(({ id, score }) => console.log(id, score));
```

There are no classes to extend and nothing to mutate. Documents are plain
objects, options are pure functions, and a collection's functions can be passed
around:

```ts
const inSale = (vector) => products.search(vector, topK(5), tagged("sale"));
await Promise.all(documents.map(products.upsert));
```

Uses the built-in `fetch`: Node 18 or newer, Deno, Bun and browsers.

## API key and errors

Pass a key with `connect(url, { apiKey })`. Failures are a rejection with `AsterError`, which has the HTTP `status`; network failures reject as `fetch` does.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh javascript
```

License: AGPL-3.0-or-later.
