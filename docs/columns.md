# Columns, full-text and sparse search

Since 1.9.0 a document can have typed values next to its vectors. They make three things
possible:

- **Search them.** Words in strings and texts are found by [full-text search](#full-text-search),
  weighted terms by [sparse search](#sparse-vectors), alone or together with vectors.
- **Refine a search.** [Filter, sort, group and sum up](#refining) the best candidates, for
  example to show every product once with its lowest price.
- **Get them back** with the hits, without a second request.

They are not made for finding documents by value alone: that would need an index per column.
For a filter that most searches use, [tags](tutorials/http-api.md) are faster.

## Try it

```bash
BASE=http://127.0.0.1:8080/v1/collections

curl -s -X PUT $BASE/shop -d '{
  "dimension": 3,
  "columns": {
    "title": {"type": "string", "search": true, "stemmer": "english", "stopwords": "english"},
    "brand": "string",
    "price": "float"
  }}'

curl -s -X POST $BASE/shop/docs -d '{"docs": [
  {"id": "1", "vector": [0.1, 0.2, 0.3], "columns": {"title": "Brass desk lamps", "brand": "acme", "price": 49.5}},
  {"id": "2", "vector": [0.1, 0.2, 0.4], "columns": {"title": "Desk lamp, black", "brand": "acme", "price": 19}},
  {"id": "3", "vector": [0.9, 0.1, 0.1], "columns": {"title": "Oak chair", "brand": "other", "price": 90}}]}'

curl -s -X POST $BASE/shop/search -d '{
  "vector": [0.1, 0.2, 0.3],
  "match": {"column": "title", "text": "lamp"},
  "columns": ["title", "price"],
  "refine": {"where": {"price": {"lt": 60}}, "group_by": "brand",
             "aggregate": {"offers": "count", "cheapest": {"min": "price"}}}}'
```

All [client libraries](tutorials/client-libraries.md#columns-and-full-text-search) do the same in
their own words.

## Types

| Type | Holds | In JSON |
| --- | --- | --- |
| `int` | Whole number of 64 bits | A number, or a string where numbers lose digits, as in JavaScript above 2^53 |
| `float` | Number of 64 bits | A number |
| `bignumber` | Exact decimal number of up to 100 digits, for money and ids beyond 64 bits | A string, `"12345678901234567890.05"`; numbers are taken too |
| `string` | Up to 256 characters | A string |
| `text` | Up to 2,000 characters | A string |
| `json` | Any JSON up to 64 KiB | As it is |
| `sparse` | [Sparse vector](#sparse-vectors) of up to 65,535 values | `{"indices": [17, 4211], "values": [0.8, 0.3]}` |

- A collection has up to 64 columns, given when it is created and fixed after that. Names have
  letters, digits, `_` and `-`, and differ from those of its vectors.
- Every value is optional. A missing one is `null` in filters and comes last in sorted hits.
- A document is replaced as a whole: columns that a write leaves out are gone.
- A collection with columns and without `dimension` has no vectors and is searched by `match`
  only. With them, every document needs one, or at least one of several named ones.

## Full-text search

`"search": true` on a `string` or `text` column indexes its words. A search with `match` finds
documents with any of the words and ranks them with [BM25](https://en.wikipedia.org/wiki/Okapi_BM25):
rare words count more, and so do words that are often in a short text.

```json
{"match": {"column": "title", "text": "desk lamp", "all": true}, "top_k": 10}
```

`all` keeps only documents with every word. These settings of a column say what a word is:

| Setting | Default | Meaning |
| --- | --- | --- |
| `tokenizer` | `word` | `word`: letters and digits, and every Chinese, Japanese or Korean character by itself. `whitespace`: whatever is between spaces, for codes such as `AB-12/3`. `prefix`: like `word`, and a word is also found by how it begins, for search as you type |
| `stemmer` | `none` | `english`: *lamps* finds *lamp* |
| `stopwords` | none | Words to ignore: `"english"`, or a list, in which `"_english_"` stands for the built-in one: `["_english_", "inc"]` |
| `lowercase` | true | *Lamp* = *lamp* |
| `fold_accents` | true | *café* = *cafe* |
| `turkish` | false | `I` and `İ` are the capitals of `ı` and `i` |
| `min_length`, `max_length` | 1, 40 | Shorter and longer words are ignored |
| `min_prefix`, `max_prefix` | 2, 12 | How much of a word `prefix` needs and indexes |
| `k1`, `b` | 1.2, 0.75 | BM25: how much repeated words count, and how much long texts are held back |

There are no phrases, fuzzy words or query syntax. For those, use a search engine.

## Sparse vectors

A `sparse` column holds the few dimensions of a very wide vector that are not 0, as models like
SPLADE and BGE-M3 write them. The score is the sum of the products of the weights that both have:

```json
{"match": {"column": "terms", "sparse": {"indices": [17, 4211], "values": [1.2, 0.4]}}}
```

Indices are whole numbers below 2^32, in any order. Weights are stored with 16 bits. The search is
exact: it finds the best documents, not nearly the best.

## Several searches in one

`match` takes a list of up to 16, and goes together with `vector`, `vectors` or `like`. This is
hybrid search: the vector finds what means the same, the words find names and numbers.

```json
{"vector": [0.1, 0.2, 0.3], "weight": 1,
 "match": [{"column": "title", "text": "lamp ab-12", "weight": 2}],
 "fusion": "rank"}
```

The results are combined as for [several vectors](tutorials/http-api.md#several-vectors-per-document):
by the position in each, or with `"fusion": "score"` by the scores. `scores` in a hit has the score
of each, that of an unnamed vector under `vector`. Scores of BM25 have no upper limit, so
`rank` is the better choice for most.

## Refining

`refine` works on the best candidates of a search, in this order:

| Key | Does |
| --- | --- |
| `candidates` | How many to look at, up to 10,000. Left out, the server begins with some hundred and looks further until enough remain |
| `where` | Keeps those with these values |
| `sort` | Orders by columns instead of the score: `"price"`, `"-price"` for the highest first, `["brand", "score"]` |
| `group_by`, `group_size` | Keeps the best 1, or `group_size`, with the same value. `top_k` and `offset` then count groups |
| `aggregate` | Numbers of every group, or of all without `group_by` |

```json
{"where": {"price": {"gte": 10, "lt": 60}, "brand": ["acme", "other"], "sold": null}}
```

- All conditions must hold. A list of objects, `"where": [{…}, {…}]`, is enough if one of them does.
- A value means equal, a list any of them, `null` missing. The operators are `eq`, `ne`, `lt`,
  `lte`, `gt`, `gte`, `in`, `not_in`, and for strings and texts `prefix` and `contains`.
- `aggregate` names its results: `{"offers": "count", "cheapest": {"min": "price"}}`, with
  `count`, `min`, `max`, `sum` and `avg`.

The answer has the hits one group after the other, and in `groups` how many belong to each:

```json
{"hits": [{"id": "2", "score": 0.03, "columns": {"title": "Desk lamp, black", "price": 19}}],
 "groups": [{"value": "acme", "hits": 1, "count": 2,
             "aggregates": {"offers": 2, "cheapest": 19}}]}
```

**Counts and sums are about the candidates, not the whole collection.** That is what keeps this
fast. For numbers that must be complete, set `candidates` above the number of documents that can
match, or count somewhere else.

A search returns up to 64 MiB of values. Beyond that it is refused with 400: ask for fewer hits or
columns.

Looking further takes another search, which counts towards `max_qps`. Give `candidates` for searches
whose filter leaves little, and they need only one.

`json` and `sparse` columns can only be compared with `null`, and `json`, `text` and `sparse` ones cannot be
grouped by.

## Expiry

`ttl_seconds` in a document makes it vanish after that time. In a collection, it is the default for
documents that do not say, and can be changed later for new ones. 0 means that they stay.

```bash
curl -s -X PUT $BASE/sessions -d '{"dimension": 3, "ttl_seconds": 86400}'
curl -s -X PUT $BASE/sessions/docs/a -d '{"vector": [1, 2, 3], "ttl_seconds": 60}'
curl -s -X PATCH $BASE/sessions -d '{"ttl_seconds": 3600}'
```

Time counts from when the server took the write. `GET` on the document has `expires_at` in
microseconds. Expired documents are not found from that moment on, and merges free their space
later, like that of deleted ones. Writing a document again starts its time again.

## How it works

Columns live in the same [segments](sstable-format.md) as the vectors, each by itself, in
compressed blocks. Filtering by price reads the prices of the candidates and nothing else.

- **Numbers** are in blocks of 1,024 rows, stored as differences to the smallest one, with as few
  bits as the largest difference needs. Floats that are decimals, such as prices, are stored as
  whole numbers.
- **Strings** that repeat are stored once per segment. Others, text and JSON are in small chunks
  compressed with zstd.
- **Words and sparse terms** are inverted indexes: for every term the rows that have it, in blocks
  of 128 with bit-packed distances. Each block knows the highest score it can give, and blocks that
  cannot reach the best hits so far are skipped without being read.
- **On disk, not in RAM.** All of this is read in place through the memory-mapped file. The
  system keeps in memory what is used, and can drop it at any time.
- **Statistics over all segments.** How rare a word is comes from the whole collection on the node,
  so a score does not depend on how rows are spread over segments. Parts of a collection with
  [virtual nodes](cluster.md#virtual-nodes) each use their own.

Measured on an Apple M-series laptop with one million rows: 1.94 bytes per word of a text and 3.25
per sparse value on disk. Median time of a search for the 10 best: 0.13 ms for one word, 0.24 for
three, 0.46 for eight, and 6.1 ms for a sparse vector with 10 values, 16.3 for 30.

One collection with vectors of 128 dimensions and five columns: a title of 8 words with an index, a
text of 40 words, a brand, a price and a stock count. Median times of one client on an Apple M4,
without HTTP (`bazel run -c opt //aster/bench:columns_bench -- 1000000`):

| Search | 200,000 rows | 1,000,000 rows |
| --- | --- | --- |
| Vector, the same as without columns | 0.10 ms | 0.11 ms |
| Vector, all columns returned | 0.39 ms | 0.41 ms |
| Three words | 0.08 ms | 0.25 ms |
| Vector and three words | 0.56 ms | 0.98 ms |
| Filter and sort 100 candidates | 0.34 ms | 0.41 ms |
| Filter and sort 1,000 candidates | 3.2 ms | 4.0 ms |
| Filter and sort 10,000 candidates | 9.3 ms | 80 ms |
| Group and sum up 1,000 candidates | 3.2 ms | 4.0 ms |

The columns and the index of the title add 125 bytes per row on disk to the 700 of the vector, its
links and the id. The vectors are evenly random, the hardest case for a graph. Finding 10,000
candidates is what takes the 80 ms; reading and sorting the columns is the small part.
