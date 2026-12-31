# Aster C++ client

C++ client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies, unless you turn on HTTPS.

C++20 on Linux and macOS. The client is one header,
[`aster_client.h`](https://github.com/cenkcorapci/Aster/blob/main/clients/cpp/aster_client.h): copy it into your project, or
use CMake:

```cmake
include(FetchContent)
FetchContent_Declare(aster GIT_REPOSITORY https://github.com/cenkcorapci/Aster
                     GIT_TAG v1.10.3 GIT_SHALLOW TRUE SOURCE_SUBDIR clients/cpp)
FetchContent_MakeAvailable(aster)
target_link_libraries(app PRIVATE aster::client)
```

```cpp
#include "aster_client.h"

using namespace aster::client;

Client aster = Client::Builder().Url("http://127.0.0.1:8080").Build();
Collection products = aster.NewCollection("products").Dimension(3).Metric("cosine").Create();

products.Upsert(
    Document::Builder("sku-1").Vector({0.1f, 0.2f, 0.3f}).Tag("sale").Metadata("Lamp").Build());

for (const Hit& hit : products.Query({0.1f, 0.2f, 0.3f}).TopK(5).Tag("sale").Run())
  std::cout << hit.id << ' ' << hit.score << '\n';
```

Every operation has an `Async` twin that returns a `std::future`:

```cpp
std::future<std::vector<Hit>> hits = products.Query(vector).TopK(5).RunAsync();
```

C++ has no TLS, so `https://` URLs need OpenSSL: set `ASTER_CLIENT_TLS=ON` in
CMake, or define `ASTER_CLIENT_TLS` and link `-lssl -lcrypto`. In Bazel the
target is `//clients/cpp:aster_client`.

## More ways to search

```cpp
products.Like("sku-1").TopK(5).Run();        // near a stored document
products.Query(vector).Offset(10).Run();     // next page
products.Query(vector).MinScore(0.7).Run();  // only good matches
```

## Several vectors per document

```cpp
Collection shop =
    aster.NewCollection("shop")
        .Vector("title", {.dimension = 384})
        .Vector("image", {.dimension = 512, .metric = "l2", .index = "ivf", .encoding = "int8"})
        .Create();

shop.Upsert(Document::Builder("sku-1").Vector("title", title).Vector("image", image).Build());

for (const Hit& hit : shop.Query("title", title).Vector("image", image).Weight("title", 2).Run()) {
  std::cout << hit.id << ' ' << hit.score << '\n';
  for (const auto& [name, score] : hit.scores)  // image -0.2, title 0.93
    std::cout << "  " << name << ' ' << score << '\n';
}

shop.Query("title", title).Run();  // only one of them
shop.Like("sku-1").Field("image").Run();
```

## Columns and full-text search

```cpp
Collection shop = aster.NewCollection("shop")
                      .Dimension(384)
                      .Column("title", {.type = "string", .search = true, .stemmer = "english"})
                      .Column("brand", "string")
                      .Column("price", "float")
                      .Column("terms", "sparse")
                      .Ttl(std::chrono::hours(24 * 30))  // unless a document says otherwise
                      .Create();

shop.Upsert(Document::Builder("sku-1")
                .Vector(vector)
                .Column("title", "Brass desk lamp")
                .Column("brand", "acme")
                .Column("price", 49.5)
                .Column("terms", SparseVector{{17, 0.8f}, {4211, 0.3f}})
                .Ttl(std::chrono::hours(1))
                .Build());

shop.Match("title", "desk lamp").Run();                               // words
shop.Match("terms", SparseVector{{17, 1.2f}}).Run();                  // a sparse vector
shop.Query(vector).Match("title", "lamp", {.weight = 2}).Run();       // both in one

std::vector<Group> offers = shop.Query(vector)
                                .Where(Column("price") < 60 && Column("brand").In({"acme", "other"}))
                                .SortBy({"price"})
                                .GroupBy("brand")  // the best of each
                                .Aggregate("offers", "count")
                                .Aggregate("cheapest", "min", "price")
                                .Select({"title", "price"})
                                .RunGroups();
for (const Group& group : offers)
  std::cout << group.value.Text() << ' ' << group.aggregates.at("cheapest").Float() << ' '
            << group.hits.at(0).columns.at("title").Text() << '\n';
```

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

See what is running, and stop it:

```cpp
Client aster = Client::Builder().Url(url).Name("shop-backend").Build();
for (const RunningQuery& query : aster.Queries()) std::cout << query.id << ' ' << query.client << '\n';
aster.StopQueries("shop-backend");
```

## Configure and manage

```cpp
Collection products = aster.NewCollection("products")
                          .Dimension(384)
                          .Metric("cosine")     // l2, dot, l1, hamming, jaccard
                          .Index("hnsw")        // ivf, flat
                          .Encoding("float32")  // float16, int10, int8, binary
                          .HnswM(32)
                          .HnswEfConstruction(200)
                          .MaxVectors(1'000'000)
                          .Create();

products.Configure().MaxVectors(2'000'000).HnswEfSearch(128).Apply();  // while it is in use
CollectionInfo info = products.Info();
CollectionStats stats = products.Stats();
products.Flush();
products.Compact();

std::vector<CollectionInfo> all = aster.ListCollections();
ServerUsage usage = aster.Usage();
aster.FlushAll();
```

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`Like`, `Offset` and `MinScore` need 1.7.0.

## Clusters

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```cpp
Collection products = client.NewCollection("products").Dimension(384)
                          .ReplicationFactor(3).ReadConsistency("one").VirtualNodes(16).Create();
products.WithConsistency("quorum").Get("sku-1");  // for one request
for (const ClusterNode& node : client.Cluster().nodes) { /* node.up, node.ready */ }
std::string text = client.Metrics();  // Prometheus text
Client again = Client::Builder().Urls({"http://127.0.0.1:8080", "http://127.0.0.1:8081"}).Build();
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `resizing_to` while the resize is in progress.

```cpp
products.Configure().VirtualNodes(32).Apply();
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```cpp
products.Configure().Datacenters({{"west", 1}, {"east", 1}}).Apply();
products.WithConsistency("local_quorum").Get("sku-1");
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```cpp
client.RemoveNode("node-3");
```

## API key and errors

Pass a key with `.ApiKey("...")` on the builder. Failures are `aster::client::Error` with the HTTP status.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
bazel test //clients/cpp:aster_client_test
```

License: AGPL-3.0-or-later.
