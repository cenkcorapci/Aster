// Package aster is the Go client for the Aster vector database. It talks to
// `aster serve` over its HTTP JSON API and needs only the standard library.
//
//	client := aster.New("http://127.0.0.1:8080", aster.WithAPIKey("secret"))
//	products, err := client.CreateCollection(ctx, "products", 3, aster.Cosine)
//
//	err = products.Upsert(ctx, aster.Doc("sku-1", 0.1, 0.2, 0.3).Tagged("sale"))
//	hits, err := products.Query(0.1, 0.2, 0.3).TopK(5).Tagged("sale").Do(ctx)
//
// Documents can also have columns: values to search, filter, sort and group by.
//
//	shop.Match("title", "lamp").Where(aster.Col("price").Lt(60)).Select("title").Do(ctx)
//
// Every call blocks and honours its context, so any of them can run in a
// goroutine. Query.Async and SearchAll do that for searches.
package aster

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strings"
	"sync"
	"time"
)

// Error is an error response from the server.
type Error struct {
	Status  int
	Message string
}

func (e *Error) Error() string { return fmt.Sprintf("aster: HTTP %d: %s", e.Status, e.Message) }

// IsNotFound reports whether err is a 404 from the server.
func IsNotFound(err error) bool {
	var e *Error
	return errors.As(err, &e) && e.Status == http.StatusNotFound
}

// Metrics for CreateCollection. A higher score is better for all of them. Hamming
// and Jaccard take vectors of only 0 and 1.
const (
	Cosine  = "cosine"
	L2      = "l2"
	Dot     = "dot"
	L1      = "l1"
	Hamming = "hamming"
	Jaccard = "jaccard"
)

// Indexes: HNSW is the fastest, IVF needs less memory, and Flat is exact because
// it reads every vector.
const (
	HNSW = "hnsw"
	IVF  = "ivf"
	Flat = "flat"
)

// Encodings: Float32 is exact, the next four are each smaller and less precise.
// Hamming and Jaccard always use Bits.
const (
	Float32 = "float32"
	Float16 = "float16"
	Int10   = "int10" // server 1.10.0 or newer
	Int8    = "int8"
	Binary  = "binary"
	Bits    = "bits"
)

// Ways to make one score from those of several vectors: FusionRank by the position
// in each, FusionScore by the mean of the scores.
const (
	FusionRank  = "rank"
	FusionScore = "score"
)

// Consistencies: how many replicas in a cluster a request waits for.
const (
	ConsistencyOne         = "one"
	ConsistencyQuorum      = "quorum"
	ConsistencyAll         = "all"
	ConsistencyLocalOne    = "local_one"
	ConsistencyLocalQuorum = "local_quorum"
	ConsistencyEachQuorum  = "each_quorum"
)

// Client is safe for concurrent use and reuses its connections.
type Client struct {
	bases  []string
	apiKey string
	name   string
	http   *http.Client
}

// Option configures New.
type Option func(*Client)

// WithAPIKey sends key with every request.
func WithAPIKey(key string) Option { return func(c *Client) { c.apiKey = key } }

// WithName says who is asking, such as the name of your service: see Client.Queries.
func WithName(name string) Option { return func(c *Client) { c.name = name } }

// WithHTTPClient replaces the default client, which times out after 30 seconds.
func WithHTTPClient(h *http.Client) Option { return func(c *Client) { c.http = h } }

// WithURLs tries these addresses in order if a connection fails. The first is
// used; later ones are only tried when the earlier cannot be reached.
func WithURLs(urls ...string) Option {
	return func(c *Client) {
		c.bases = c.bases[:0]
		for _, url := range urls {
			c.bases = append(c.bases, strings.TrimRight(url, "/"))
		}
	}
}

// New returns a client for a server such as "http://127.0.0.1:8080". It
// performs no I/O.
func New(baseURL string, opts ...Option) *Client {
	transport := http.DefaultTransport.(*http.Transport).Clone()
	transport.MaxIdleConnsPerHost = 64 // the default of 2 reconnects under load
	c := &Client{
		bases: []string{strings.TrimRight(baseURL, "/")},
		http:  &http.Client{Timeout: 30 * time.Second, Transport: transport},
	}
	for _, o := range opts {
		o(c)
	}
	return c
}

func (c *Client) do(ctx context.Context, method, path string, in, out any) error {
	text, err := c.exchange(ctx, method, path, in)
	if err != nil || out == nil {
		return err
	}
	dec := json.NewDecoder(bytes.NewReader([]byte(text)))
	dec.UseNumber() // a float64 cannot hold every int of a column
	return dec.Decode(out)
}

func (c *Client) exchange(ctx context.Context, method, path string, in any) (string, error) {
	var last error
	for _, base := range c.bases {
		text, err := c.exchangeOne(ctx, base, method, path, in)
		if err == nil {
			return text, nil
		}
		var answer *Error
		if errors.As(err, &answer) || ctx.Err() != nil {
			return "", err
		}
		last = err // no answer: try the next address
	}
	if last == nil {
		return "", errors.New("aster: no URL")
	}
	return "", last
}

func (c *Client) exchangeOne(ctx context.Context, base, method, path string, in any) (string, error) {
	var body io.Reader
	if in != nil {
		b, err := json.Marshal(in)
		if err != nil {
			return "", err
		}
		body = bytes.NewReader(b)
	}
	req, err := http.NewRequestWithContext(ctx, method, base+path, body)
	if err != nil {
		return "", err
	}
	if in != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if c.apiKey != "" {
		req.Header.Set("X-API-Key", c.apiKey)
	}
	if c.name != "" {
		req.Header.Set("X-Aster-Client", c.name)
	}
	resp, err := c.http.Do(req)
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()
	data, err := io.ReadAll(resp.Body)
	if err != nil {
		return "", err
	}
	if resp.StatusCode >= 300 {
		var e struct{ Error string }
		if json.Unmarshal(data, &e) != nil || e.Error == "" {
			e.Error = string(data)
		}
		return "", &Error{Status: resp.StatusCode, Message: e.Error}
	}
	return string(data), nil
}

// Health returns nil when the server answers.
func (c *Client) Health(ctx context.Context) error {
	return c.do(ctx, http.MethodGet, "/health", nil, nil)
}

// Metrics returns the raw Prometheus text from /metrics.
func (c *Client) Metrics(ctx context.Context) (string, error) {
	return c.exchange(ctx, http.MethodGet, "/metrics", nil)
}

// A Setting configures a collection in CreateCollection. Those that are a
// LiveSetting can be changed later with Configure. Limits default to 0, which means
// unlimited; requests over a limit fail with status 429.
type Setting interface {
	setting() (name string, value any)
}

// LiveSetting is a Setting for Configure too.
type LiveSetting struct {
	name  string
	value any
}

func (s LiveSetting) setting() (string, any) { return s.name, s.value }

// fixed is a Setting for new collections only.
type fixed struct {
	name  string
	value any
}

func (s fixed) setting() (string, any) { return s.name, s.value }

// Index sets how vectors are searched: HNSW (the default), IVF or Flat. It is
// fixed once the collection exists.
func Index(kind string) Setting { return fixed{"index", kind} }

// Encoding sets how vectors are stored: Float32 (the default), Float16, Int10,
// Int8 or Binary. It is fixed once the collection exists.
func Encoding(kind string) Setting { return fixed{"encoding", kind} }

// HNSWM sets the links per node of the search graph. The default is 16. It is
// fixed once the collection exists.
func HNSWM(n int) Setting { return fixed{"hnsw_m", n} }

// HNSWEfConstruction sets the effort of building the search graph. The default is
// 128. It is fixed once the collection exists.
func HNSWEfConstruction(n int) Setting { return fixed{"hnsw_ef_construction", n} }

// HNSWEfSearch sets EfSearch for queries that give none. The default is 64.
func HNSWEfSearch(n int) LiveSetting { return LiveSetting{"hnsw_ef_search", n} }

// IVFLists sets the lists per segment of an IVF index. The default is the square
// root of the number of vectors. It is fixed once the collection exists.
func IVFLists(n int) Setting { return fixed{"ivf_lists", n} }

// IVFProbes sets Probes for queries that give none. The default is a tenth of the
// lists, at least 8.
func IVFProbes(n int) LiveSetting { return LiveSetting{"ivf_probes", n} }

// MaxVectors limits how many documents the collection may hold.
func MaxVectors(n int64) LiveSetting { return LiveSetting{"max_vectors", n} }

// MemoryBudgetBytes limits the memory for writes that are not on disk yet.
func MemoryBudgetBytes(n int64) LiveSetting { return LiveSetting{"memory_budget_bytes", n} }

// MaxQPS limits the searches per second.
func MaxQPS(n int64) LiveSetting { return LiveSetting{"max_qps", n} }

// StorageQuotaBytes limits the size of the vectors: count x dimension x 4 bytes.
func StorageQuotaBytes(n int64) LiveSetting { return LiveSetting{"storage_quota_bytes", n} }

// ReplicationFactor sets how many nodes of a cluster have a copy (server 1.8.0 or
// newer). The default is that of the server, normally 3.
func ReplicationFactor(n int) LiveSetting { return LiveSetting{"replication_factor", n} }

// Datacenters sets the number of copies in each data center. Configure with an
// empty map to clear the placement policy.
func Datacenters(copies map[string]int) LiveSetting {
	placement := make(map[string]int, len(copies))
	for datacenter, count := range copies {
		placement[datacenter] = count
	}
	return LiveSetting{"datacenters", placement}
}

// WriteConsistency sets how many copies a write waits for in a cluster.
func WriteConsistency(level string) LiveSetting { return LiveSetting{"write_consistency", level} }

// ReadConsistency sets how many copies a read or a search asks in a cluster.
func ReadConsistency(level string) LiveSetting { return LiveSetting{"read_consistency", level} }

// VirtualNodes splits the collection into so many parts, 1 to 64, that each find
// their own nodes in a cluster. The default is 1. Configure starts a resize.
func VirtualNodes(n int) LiveSetting { return LiveSetting{"virtual_nodes", n} }

// TTL makes documents vanish after this time, rounded up to seconds, unless they say
// otherwise (server 1.9.0 or newer). 0, the default, is never. A change is for
// documents written from then on.
func TTL(d time.Duration) LiveSetting { return LiveSetting{"ttl_seconds", seconds(d)} }

// seconds rounds away from 0, which would mean forever. The server refuses negative ones.
func seconds(d time.Duration) int64 {
	n := int64(d / time.Second)
	if rest := d % time.Second; rest > 0 {
		n++
	} else if rest < 0 {
		n--
	}
	return n
}

// VectorConfig is a named vector of a collection. Only Dimension is needed: the
// metric is Cosine, the index HNSW and the encoding Float32 unless set, and the
// other settings default to the collection's.
type VectorConfig struct {
	Dimension          int    `json:"dimension"`
	Metric             string `json:"metric,omitempty"`
	Index              string `json:"index,omitempty"`
	Encoding           string `json:"encoding,omitempty"`
	HNSWM              int    `json:"hnsw_m,omitempty"`
	HNSWEfConstruction int    `json:"hnsw_ef_construction,omitempty"`
	HNSWEfSearch       int    `json:"hnsw_ef_search,omitempty"`
	IVFLists           int    `json:"ivf_lists,omitempty"`
	IVFProbes          int    `json:"ivf_probes,omitempty"`
}

// PerVector has a value for each named vector, or column. A nil *PerVector is empty
// and safe to use. It is used by pointer so that Hit and CollectionInfo work with ==.
type PerVector[T any] map[string]T

// Get returns the value for a name, and whether there is one.
func (p *PerVector[T]) Get(name string) (T, bool) {
	value, ok := p.All()[name]
	return value, ok
}

// All returns the values by name.
func (p *PerVector[T]) All() map[string]T {
	if p == nil {
		return nil
	}
	return *p
}

// CollectionInfo is the configuration of a collection. A limit of 0 means
// unlimited. Settings that the server does not report are 0 or empty: all of them
// on Aster Cloud and before 1.6.0, and IVFLists and IVFProbes unless they were set.
type CollectionInfo struct {
	Name               string `json:"name"`
	Dimension          int    `json:"dimension"`
	Metric             string `json:"metric"`
	HNSWM              int    `json:"hnsw_m"`
	HNSWEfConstruction int    `json:"hnsw_ef_construction"`
	HNSWEfSearch       int    `json:"hnsw_ef_search"`
	MaxVectors         int64  `json:"max_vectors"`
	MemoryBudgetBytes  int64  `json:"memory_budget_bytes"`
	MaxQPS             int64  `json:"max_qps"`
	StorageQuotaBytes  int64  `json:"storage_quota_bytes"`
	Index              string `json:"index,omitempty"`
	Encoding           string `json:"encoding,omitempty"`
	IVFLists           int    `json:"ivf_lists,omitempty"`
	IVFProbes          int    `json:"ivf_probes,omitempty"`
	// Vectors has the named vectors, if there are any. Metric, Index and Encoding
	// are then empty, and Dimension is the total.
	Vectors *PerVector[VectorConfig] `json:"vectors,omitempty"`
	// Columns has the columns with all their settings, if there are any.
	Columns *PerVector[ColumnConfig] `json:"columns,omitempty"`
	// TTLSeconds is how long documents stay that do not say. 0 is forever.
	TTLSeconds   int64 `json:"ttl_seconds,omitempty"`
	VirtualNodes int   `json:"virtual_nodes,omitempty"`
	// ResizingTo is the target part count during a resize, or zero.
	ResizingTo int `json:"resizing_to,omitempty"`
	// The rest is reported by clusters only. Replicas are the nodes that have a copy
	// (a pointer so that == works), and Moving tells whether copies are being moved.
	ReplicationFactor int             `json:"replication_factor,omitempty"`
	WriteConsistency  string          `json:"write_consistency,omitempty"`
	ReadConsistency   string          `json:"read_consistency,omitempty"`
	Replicas          *[]string       `json:"replicas,omitempty"`
	Moving            bool            `json:"moving,omitempty"`
	Datacenters       *map[string]int `json:"datacenters,omitempty"`
}

// CollectionStats are live numbers of a collection. Aster Cloud reports only
// Vectors and Segments.
type CollectionStats struct {
	// Vectors includes deleted and replaced documents until they are compacted.
	Vectors  int64 `json:"vectors_estimate"`
	Segments int   `json:"segment_count"`
	// BufferedDocuments are not in a segment yet.
	BufferedDocuments int64 `json:"memtable_rows"`
	WriteMemoryBytes  int64 `json:"write_memory_bytes"`
	// CompactionBacklog counts segments above the number the server aims for.
	CompactionBacklog int `json:"compaction_backlog"`
	// MergePending tells whether segments will be merged once writes pause.
	MergePending bool `json:"idle_merge_pending"`
}

// Usage holds totals of a server. The operations are counted since it started.
type Usage struct {
	Collections int   `json:"collections"`
	Vectors     int64 `json:"vectors_estimate"`
	Upserts     int64 `json:"upserts"`
	Deletes     int64 `json:"deletes"`
	Searches    int64 `json:"searches"`
	Gets        int64 `json:"gets"`
}

// ClusterNode is a node of a cluster, as the node that was asked sees it.
type ClusterNode struct {
	ID      string `json:"id"`
	Address string `json:"address"`
	Up      bool   `json:"up"`
	// Ready tells whether the node takes requests.
	Ready bool `json:"ready"`
	// Error is what is wrong, or empty.
	Error      string `json:"error"`
	Datacenter string `json:"datacenter"`
	Rack       string `json:"rack"`
	State      string `json:"state"`
	Voter      bool   `json:"voter"`
}

// Cluster is the state of a cluster. A single server is not Enabled and has no Nodes.
type Cluster struct {
	Enabled bool `json:"enabled"`
	// NodeID is the node that answered.
	NodeID  string        `json:"node_id"`
	Nodes   []ClusterNode `json:"nodes"`
	Epoch   uint64        `json:"epoch"`
	Settled bool          `json:"settled"`
}

// Cluster returns the nodes of the cluster and their state (server 1.8.0 or newer).
func (c *Client) Cluster(ctx context.Context) (Cluster, error) {
	var out Cluster
	err := c.do(ctx, http.MethodGet, "/v1/cluster", nil, &out)
	return out, err
}

// RemoveNode starts removing a node. Force skips draining the node first.
func (c *Client) RemoveNode(ctx context.Context, id string, force bool) error {
	path := "/v1/cluster/nodes/" + url.PathEscape(id)
	if force {
		path += "?force=true"
	}
	return c.do(ctx, http.MethodDelete, path, nil, nil)
}

// RunningQuery is a search that the server is working on.
type RunningQuery struct {
	ID string `json:"id"`
	// Client is the name from WithName, or empty.
	Client     string `json:"client"`
	Collection string `json:"collection"`
	Operation  string `json:"operation"`
	RunningMS  int64  `json:"running_ms"`
}

// Queries returns the searches that are running, the longest first (server 1.9.0 or
// newer): those of the clients with this name, see WithName, or all if it is empty.
func (c *Client) Queries(ctx context.Context, clientName string) ([]RunningQuery, error) {
	path := "/v1/queries"
	if clientName != "" {
		path += queriesOf(clientName)
	}
	var out struct{ Queries []RunningQuery }
	err := c.do(ctx, http.MethodGet, path, nil, &out)
	return out.Queries, err
}

// StopQuery stops one of Queries. Whoever waits for it gets an *Error with status
// 499. IsNotFound(err) tells when it is not running.
func (c *Client) StopQuery(ctx context.Context, id string) error {
	return c.do(ctx, http.MethodDelete, "/v1/queries/"+url.PathEscape(id), nil, nil)
}

// StopQueries stops all searches of the clients with this name and returns how many.
func (c *Client) StopQueries(ctx context.Context, clientName string) (int, error) {
	var out struct{ Stopped int }
	err := c.do(ctx, http.MethodDelete, "/v1/queries"+queriesOf(clientName), nil, &out)
	return out.Stopped, err
}

// queriesOf writes spaces as %20: the server does not read + as one.
func queriesOf(clientName string) string {
	return "?client=" + strings.ReplaceAll(url.QueryEscape(clientName), "+", "%20")
}

// ListCollections describes every collection.
func (c *Client) ListCollections(ctx context.Context) ([]CollectionInfo, error) {
	var out struct{ Collections []CollectionInfo }
	err := c.do(ctx, http.MethodGet, "/v1/collections", nil, &out)
	return out.Collections, err
}

// Usage returns totals of the server.
func (c *Client) Usage(ctx context.Context) (Usage, error) {
	var out Usage
	err := c.do(ctx, http.MethodGet, "/v1/usage", nil, &out)
	return out, err
}

// FlushAll flushes every collection, for example before a shutdown, and returns
// how many.
func (c *Client) FlushAll(ctx context.Context) (int, error) {
	var out struct {
		Flushed int `json:"collections_flushed"`
	}
	err := c.do(ctx, http.MethodPost, "/v1/admin/drain", nil, &out)
	return out.Flushed, err
}

// CreateCollection creates a collection, or returns the existing one of that
// name unchanged. metric is one of the constants, such as Cosine.
//
//	client.CreateCollection(ctx, "products", 384, aster.Cosine, aster.MaxVectors(1_000_000))
func (c *Client) CreateCollection(ctx context.Context, name string, dimension int, metric string, settings ...Setting) (*Collection, error) {
	return c.create(ctx, name, map[string]any{"dimension": dimension, "metric": metric}, settings)
}

// CreateCollectionWithVectors is CreateCollection for documents with several
// vectors (server 1.7.0 or newer). Each has its own metric, index and encoding.
//
//	client.CreateCollectionWithVectors(ctx, "shop", map[string]aster.VectorConfig{
//		"title": {Dimension: 384},
//		"image": {Dimension: 512, Metric: aster.L2, Index: aster.IVF},
//	})
func (c *Client) CreateCollectionWithVectors(ctx context.Context, name string, vectors map[string]VectorConfig, settings ...Setting) (*Collection, error) {
	return c.create(ctx, name, map[string]any{"vectors": vectors}, settings)
}

// CreateCollectionWithoutVectors is CreateCollection for documents that have only
// columns, found with Match and MatchSparse (server 1.9.0 or newer).
//
//	client.CreateCollectionWithoutVectors(ctx, "articles", map[string]aster.ColumnConfig{
//		"body": {Type: aster.TextColumn, Search: true},
//	})
func (c *Client) CreateCollectionWithoutVectors(ctx context.Context, name string, columns map[string]ColumnConfig, settings ...Setting) (*Collection, error) {
	return c.create(ctx, name, map[string]any{"columns": columns}, settings)
}

func (c *Client) create(ctx context.Context, name string, in map[string]any, settings []Setting) (*Collection, error) {
	col := c.Collection(name)
	for _, s := range settings {
		key, value := s.setting()
		in[key] = value
	}
	if err := c.do(ctx, http.MethodPut, col.path, in, nil); err != nil {
		return nil, err
	}
	return col, nil
}

// Collection returns a handle; it performs no I/O.
func (c *Client) Collection(name string) *Collection {
	return &Collection{client: c, path: "/v1/collections/" + url.PathEscape(name)}
}

// Collection is a handle to one collection.
type Collection struct {
	client *Client
	path   string
	query  string
}

// WithConsistency returns a handle whose reads, writes and searches wait for this many
// replicas (server 1.8.0 or newer), whatever the collection is set to:
//
//	products.WithConsistency(aster.ConsistencyAll).Get(ctx, "sku-1")
func (c *Collection) WithConsistency(level string) *Collection {
	return &Collection{client: c.client, path: c.path, query: "?consistency=" + url.QueryEscape(level)}
}

// Vectors are named vectors: Vectors{"title": {0.1, 0.2}, "image": {0.3, 0.4}}.
type Vectors map[string][]float32

// Document is a stored vector, or several named ones in Vectors, or only Columns. A
// zero Timestamp means "now" when writing; the newest timestamp wins.
type Document struct {
	ID        string    `json:"id"`
	Vector    []float32 `json:"vector,omitempty"`
	Tags      []string  `json:"tags,omitempty"`
	Timestamp int64     `json:"timestamp,omitempty"`
	Metadata  string    `json:"metadata,omitempty"`
	Vectors   Vectors   `json:"vectors,omitempty"`
	Columns   Columns   `json:"columns,omitempty"`
	// TTL is for writing: the document vanishes after this time, rounded up to
	// seconds. 0 is never, and nil what the collection says. See Document.WithTTL.
	TTL *time.Duration `json:"-"`
	// ExpiresAt is when a document that was read vanishes, in microseconds since
	// 1970, or 0 for never. It is not written.
	ExpiresAt int64 `json:"expires_at,omitempty"`
}

// written is a Document as the server takes it.
type written struct {
	Document
	TTLSeconds *int64 `json:"ttl_seconds,omitempty"`
	ExpiresAt  int64  `json:"expires_at,omitempty"` // hides that of Document
}

func write(d Document) written {
	out := written{Document: d}
	if d.TTL != nil {
		n := seconds(*d.TTL)
		out.TTLSeconds = &n
	}
	return out
}

// Doc returns a document for Upsert: Doc("sku-1", vector...).Tagged("sale").
func Doc(id string, vector ...float32) Document { return Document{ID: id, Vector: vector} }

// WithVector returns a copy with one more named vector:
// Doc("sku-1").WithVector("title", title...).WithVector("image", image...).
func (d Document) WithVector(name string, vector ...float32) Document {
	vectors := Vectors{name: vector}
	for n, v := range d.Vectors {
		if n != name {
			vectors[n] = v
		}
	}
	d.Vectors = vectors
	return d
}

// Tagged returns a copy with more tags.
func (d Document) Tagged(tags ...string) Document {
	d.Tags = append(d.Tags[:len(d.Tags):len(d.Tags)], tags...)
	return d
}

// WithColumn returns a copy with one more column. value is a number, a string, a
// Sparse, a *big.Int, *big.Rat or *big.Float for a bignumber (or a string with its
// digits), or for a json column anything that encoding/json can write.
func (d Document) WithColumn(name string, value any) Document {
	columns := Columns{name: value}
	for n, v := range d.Columns {
		if n != name {
			columns[n] = v
		}
	}
	d.Columns = columns
	return d
}

// WithTTL returns a copy that vanishes after this time, rounded up to seconds,
// whatever the collection says. 0 is never.
func (d Document) WithTTL(ttl time.Duration) Document {
	d.TTL = &ttl
	return d
}

// WithMetadata returns a copy with this free text.
func (d Document) WithMetadata(text string) Document {
	d.Metadata = text
	return d
}

// Hit is a search result. A higher score is better for every metric.
type Hit struct {
	ID    string  `json:"id"`
	Score float64 `json:"score"`
	// Scores has the score in each searched vector that the document has. It is
	// nil unless several vectors or columns were searched; an unnamed vector is
	// called "vector".
	Scores *PerVector[float64] `json:"scores,omitempty"`
	// Columns has what Query.Select asked for. It is a pointer so that == works, and
	// its methods are safe on nil.
	Columns *Columns `json:"columns,omitempty"`
}

// SearchOptions tunes a search. Zero values use the server's defaults.
type SearchOptions struct {
	TopK     int      `json:"top_k,omitempty"`
	EfSearch int      `json:"ef_search,omitempty"`
	Tags     []string `json:"tags,omitempty"`
	Offset   int      `json:"offset,omitempty"`
	MinScore *float64 `json:"min_score,omitempty"`
	Probes   int      `json:"probes,omitempty"`
	FastTags bool     `json:"fast_tags,omitempty"` // see Query.FastTags
}

func (c *Collection) doc(id string) string { return c.path + "/docs/" + url.PathEscape(id) + c.query }

// Upsert inserts or replaces one document.
func (c *Collection) Upsert(ctx context.Context, d Document) error {
	return c.client.do(ctx, http.MethodPut, c.doc(d.ID), write(d), nil)
}

// UpsertBatch writes many documents in one request (server 1.2.0 or newer).
// Requests are limited to 16 MiB and 10,000 documents with distinct ids.
func (c *Collection) UpsertBatch(ctx context.Context, docs []Document) error {
	in := struct {
		Docs []written `json:"docs"`
	}{make([]written, len(docs))}
	for i, d := range docs {
		in.Docs[i] = write(d)
	}
	return c.client.do(ctx, http.MethodPost, c.path+"/docs"+c.query, in, nil)
}

// Get returns a document; IsNotFound(err) tells when there is none.
func (c *Collection) Get(ctx context.Context, id string) (*Document, error) {
	var d Document
	if err := c.client.do(ctx, http.MethodGet, c.doc(id), nil, &d); err != nil {
		return nil, err
	}
	return &d, nil
}

// Delete removes a document.
func (c *Collection) Delete(ctx context.Context, id string) error {
	return c.client.do(ctx, http.MethodDelete, c.doc(id), nil, nil)
}

// Query is a search under construction. Its methods return changed copies, so a
// query can be kept, refined and used from several goroutines.
type Query struct {
	collection *Collection
	in         searchRequest
}

type searchRequest struct {
	Vector  []float32          `json:"vector,omitempty"`
	Vectors Vectors            `json:"vectors,omitempty"`
	Like    string             `json:"like,omitempty"`
	Weights map[string]float64 `json:"weights,omitempty"`
	Fusion  string             `json:"fusion,omitempty"`
	Fields  []string           `json:"fields,omitempty"`
	Match   []match            `json:"match,omitempty"`
	Weight  *float64           `json:"weight,omitempty"`
	Columns []string           `json:"columns,omitempty"`
	Refine  map[string]any     `json:"refine,omitempty"`
	SearchOptions
}

// Result is the outcome of an asynchronous search.
type Result struct {
	Hits []Hit
	Err  error
	// Groups is what Query.Groups returns.
	Groups []Group
}

// Query starts a search: Query(vector...).TopK(5).Do(ctx).
func (c *Collection) Query(vector ...float32) Query {
	return Query{c, searchRequest{Vector: vector}}
}

// QueryVectors starts a search near one or more named vectors. With several, it
// finds what is near in all of them together (server 1.7.0 or newer).
//
//	shop.QueryVectors(aster.Vectors{"title": title, "image": image}).Weight("title", 2).Do(ctx)
func (c *Collection) QueryVectors(vectors Vectors) Query {
	return Query{c, searchRequest{Vectors: vectors}}
}

// Like starts a search near a stored document, which is not among the hits (server
// 1.7.0 or newer). IsNotFound(err) tells when there is no such document.
func (c *Collection) Like(id string) Query { return Query{c, searchRequest{Like: id}} }

// TopK sets how many documents to return. The default is 10.
func (q Query) TopK(k int) Query {
	q.in.TopK = k
	return q
}

// EfSearch trades speed for recall: higher finds more of the true neighbours.
func (q Query) EfSearch(ef int) Query {
	q.in.EfSearch = ef
	return q
}

// Tagged keeps only documents that carry all of these tags.
func (q Query) Tagged(tags ...string) Query {
	t := q.in.Tags
	q.in.Tags = append(t[:len(t):len(t)], tags...)
	return q
}

// FastTags, with Tagged, allows to use the HNSW index where that is faster (server
// 1.10.0 or newer). That is when many documents carry the tags. Like a search without
// tags it may then miss one; the default is exact.
func (q Query) FastTags() Query {
	q.in.FastTags = true
	return q
}

// Offset leaves out this many of the best, to get the next page.
func (q Query) Offset(n int) Query {
	q.in.Offset = n
	return q
}

// MinScore keeps only documents that score at least this much.
func (q Query) MinScore(score float64) Query {
	q.in.MinScore = &score
	return q
}

// Probes is EfSearch for IVF indexes: how many lists to read.
func (q Query) Probes(n int) Query {
	q.in.Probes = n
	return q
}

// Weight sets how much a named vector counts. The default is 1.
func (q Query) Weight(vector string, weight float64) Query {
	weights := map[string]float64{vector: weight}
	for v, w := range q.in.Weights {
		if v != vector {
			weights[v] = w
		}
	}
	q.in.Weights = weights
	return q
}

// Fusion sets how the scores of several vectors and columns become one: FusionRank (the
// default) or FusionScore.
func (q Query) Fusion(method string) Query {
	q.in.Fusion = method
	return q
}

// Fields sets the named vectors that a Like query compares. The default is all
// that the document has.
func (q Query) Fields(vectors ...string) Query {
	q.in.Fields = vectors
	return q
}

// Do returns the nearest documents, best first.
func (q Query) Do(ctx context.Context) ([]Hit, error) {
	hits, _, err := q.run(ctx)
	return hits, err
}

// Groups runs a search with GroupBy or Aggregate and returns its groups, best first,
// with their hits. With Aggregate alone, all hits are one group; without both there
// are no groups.
func (q Query) Groups(ctx context.Context) ([]Group, error) {
	_, groups, err := q.run(ctx)
	return groups, err
}

func (q Query) run(ctx context.Context) ([]Hit, []Group, error) {
	var out struct {
		Hits   []Hit `json:"hits"`
		Groups []struct {
			Value      any     `json:"value"`
			Hits       int     `json:"hits"`
			Count      int64   `json:"count"`
			Aggregates Columns `json:"aggregates"`
		} `json:"groups"`
	}
	err := q.collection.client.do(ctx, http.MethodPost, q.collection.path+"/search"+q.collection.query, q.in, &out)
	if err != nil {
		return nil, nil, err
	}
	var groups []Group
	rest := out.Hits // one group after the other
	for _, g := range out.Groups {
		if g.Hits < 0 || g.Hits > len(rest) {
			return nil, nil, errors.New("aster: the groups in the response do not fit its hits")
		}
		groups = append(groups, Group{Value: g.Value, Hits: rest[:g.Hits:g.Hits], Count: g.Count, Aggregates: g.Aggregates})
		rest = rest[g.Hits:]
	}
	return out.Hits, groups, nil
}

// Async runs the search in a goroutine. The channel delivers one result and is
// then closed; it need not be read.
func (q Query) Async(ctx context.Context) <-chan Result {
	out := make(chan Result, 1)
	go func() {
		defer close(out)
		hits, groups, err := q.run(ctx)
		out <- Result{Hits: hits, Err: err, Groups: groups}
	}()
	return out
}

// SearchAll runs queries concurrently, at most 16 at a time, and returns their
// hits in the order of the queries. The first failure cancels the others.
func SearchAll(ctx context.Context, queries ...Query) ([][]Hit, error) {
	ctx, cancel := context.WithCancelCause(ctx)
	defer cancel(nil)
	all := make([][]Hit, len(queries))
	slots := make(chan struct{}, 16)
	var wg sync.WaitGroup
	for i, q := range queries {
		slots <- struct{}{}
		wg.Add(1)
		go func(i int, q Query) {
			defer func() { <-slots; wg.Done() }()
			hits, err := q.Do(ctx)
			if err != nil {
				cancel(err)
			}
			all[i] = hits
		}(i, q)
	}
	wg.Wait()
	if err := context.Cause(ctx); err != nil {
		return nil, err
	}
	return all, nil
}

// Search is Query in one call.
func (c *Collection) Search(ctx context.Context, vector []float32, opts SearchOptions) ([]Hit, error) {
	return Query{c, searchRequest{Vector: vector, SearchOptions: opts}}.Do(ctx)
}

// Info returns the configuration.
func (c *Collection) Info(ctx context.Context) (CollectionInfo, error) {
	var out CollectionInfo
	err := c.client.do(ctx, http.MethodGet, c.path, nil, &out)
	return out, err
}

// Configure changes settings of the running collection and returns the new
// configuration (server 1.6.0 or newer). Settings not given stay as they are. The
// others, such as columns and the index type, are fixed when a collection is created.
//
//	products.Configure(ctx, aster.MaxVectors(2_000_000), aster.HNSWEfSearch(128))
func (c *Collection) Configure(ctx context.Context, settings ...LiveSetting) (CollectionInfo, error) {
	in := map[string]any{}
	for _, s := range settings {
		in[s.name] = s.value
	}
	var out CollectionInfo
	err := c.client.do(ctx, http.MethodPatch, c.path, in, &out)
	return out, err
}

// Stats returns live numbers.
func (c *Collection) Stats(ctx context.Context) (CollectionStats, error) {
	var out CollectionStats
	err := c.client.do(ctx, http.MethodGet, c.path+"/stats", nil, &out)
	return out, err
}

// Compact merges all segments and reclaims the space of deleted documents. Flush
// first to include recent ones. It can take longer than the default timeout of 30
// seconds, see WithHTTPClient; the server finishes the work regardless.
func (c *Collection) Compact(ctx context.Context) error {
	return c.client.do(ctx, http.MethodPost, c.path+"/compact", nil, nil)
}

// Flush seals recent writes and waits for their index.
func (c *Collection) Flush(ctx context.Context) error {
	return c.client.do(ctx, http.MethodPost, c.path+"/flush", nil, nil)
}

// Drop deletes the collection and its data.
func (c *Collection) Drop(ctx context.Context) error {
	return c.client.do(ctx, http.MethodDelete, c.path, nil, nil)
}
