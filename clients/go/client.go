// Package aster is the Go client for the Aster vector database. It talks to
// `aster serve` over its HTTP JSON API and needs only the standard library.
//
//	client := aster.New("http://127.0.0.1:8080", aster.WithAPIKey("secret"))
//	products, err := client.CreateCollection(ctx, "products", 3, aster.Cosine)
//
//	err = products.Upsert(ctx, aster.Doc("sku-1", 0.1, 0.2, 0.3).Tagged("sale"))
//	hits, err := products.Query(0.1, 0.2, 0.3).TopK(5).Tagged("sale").Do(ctx)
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

// Metrics for CreateCollection. A higher score is better for all of them.
const (
	Cosine = "cosine"
	L2     = "l2"
	Dot    = "dot"
)

// Client is safe for concurrent use and reuses its connections.
type Client struct {
	base   string
	apiKey string
	http   *http.Client
}

// Option configures New.
type Option func(*Client)

// WithAPIKey sends key with every request.
func WithAPIKey(key string) Option { return func(c *Client) { c.apiKey = key } }

// WithHTTPClient replaces the default client, which times out after 30 seconds.
func WithHTTPClient(h *http.Client) Option { return func(c *Client) { c.http = h } }

// New returns a client for a server such as "http://127.0.0.1:8080". It
// performs no I/O.
func New(baseURL string, opts ...Option) *Client {
	transport := http.DefaultTransport.(*http.Transport).Clone()
	transport.MaxIdleConnsPerHost = 64 // the default of 2 reconnects under load
	c := &Client{
		base: strings.TrimRight(baseURL, "/"),
		http: &http.Client{Timeout: 30 * time.Second, Transport: transport},
	}
	for _, o := range opts {
		o(c)
	}
	return c
}

func (c *Client) do(ctx context.Context, method, path string, in, out any) error {
	var body io.Reader
	if in != nil {
		b, err := json.Marshal(in)
		if err != nil {
			return err
		}
		body = bytes.NewReader(b)
	}
	req, err := http.NewRequestWithContext(ctx, method, c.base+path, body)
	if err != nil {
		return err
	}
	if in != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if c.apiKey != "" {
		req.Header.Set("X-API-Key", c.apiKey)
	}
	resp, err := c.http.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	data, err := io.ReadAll(resp.Body)
	if err != nil {
		return err
	}
	if resp.StatusCode >= 300 {
		var e struct{ Error string }
		if json.Unmarshal(data, &e) != nil || e.Error == "" {
			e.Error = string(data)
		}
		return &Error{Status: resp.StatusCode, Message: e.Error}
	}
	if out == nil {
		return nil
	}
	return json.Unmarshal(data, out)
}

// Health returns nil when the server answers.
func (c *Client) Health(ctx context.Context) error {
	return c.do(ctx, http.MethodGet, "/health", nil, nil)
}

// CreateCollection creates a collection, or returns the existing one of that
// name. metric is Cosine, L2 or Dot.
func (c *Client) CreateCollection(ctx context.Context, name string, dimension int, metric string) (*Collection, error) {
	col := c.Collection(name)
	in := struct {
		Dimension int    `json:"dimension"`
		Metric    string `json:"metric"`
	}{dimension, metric}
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
}

// Document is a stored vector. A zero Timestamp means "now" when writing; the
// newest timestamp wins.
type Document struct {
	ID        string    `json:"id"`
	Vector    []float32 `json:"vector"`
	Tags      []string  `json:"tags,omitempty"`
	Timestamp int64     `json:"timestamp,omitempty"`
	Metadata  string    `json:"metadata,omitempty"`
}

// Doc returns a document for Upsert: Doc("sku-1", vector...).Tagged("sale").
func Doc(id string, vector ...float32) Document { return Document{ID: id, Vector: vector} }

// Tagged returns a copy with more tags.
func (d Document) Tagged(tags ...string) Document {
	d.Tags = append(d.Tags[:len(d.Tags):len(d.Tags)], tags...)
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
}

// SearchOptions tunes a search. Zero values use the server's defaults.
type SearchOptions struct {
	TopK     int      `json:"top_k,omitempty"`
	EfSearch int      `json:"ef_search,omitempty"`
	Tags     []string `json:"tags,omitempty"`
}

func (c *Collection) doc(id string) string { return c.path + "/docs/" + url.PathEscape(id) }

// Upsert inserts or replaces one document.
func (c *Collection) Upsert(ctx context.Context, d Document) error {
	return c.client.do(ctx, http.MethodPut, c.doc(d.ID), d, nil)
}

// UpsertBatch writes many documents in one request (server 1.2.0 or newer).
// Requests are limited to 16 MiB and 10,000 documents with distinct ids.
func (c *Collection) UpsertBatch(ctx context.Context, docs []Document) error {
	in := struct {
		Docs []Document `json:"docs"`
	}{append([]Document{}, docs...)}
	return c.client.do(ctx, http.MethodPost, c.path+"/docs", in, nil)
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
	vector     []float32
	options    SearchOptions
}

// Result is the outcome of an asynchronous search.
type Result struct {
	Hits []Hit
	Err  error
}

// Query starts a search: Query(vector...).TopK(5).Do(ctx).
func (c *Collection) Query(vector ...float32) Query { return Query{collection: c, vector: vector} }

// TopK sets how many documents to return. The default is 10.
func (q Query) TopK(k int) Query {
	q.options.TopK = k
	return q
}

// EfSearch trades speed for recall: higher finds more of the true neighbours.
func (q Query) EfSearch(ef int) Query {
	q.options.EfSearch = ef
	return q
}

// Tagged keeps only documents that carry all of these tags.
func (q Query) Tagged(tags ...string) Query {
	t := q.options.Tags
	q.options.Tags = append(t[:len(t):len(t)], tags...)
	return q
}

// Do returns the nearest documents, best first.
func (q Query) Do(ctx context.Context) ([]Hit, error) {
	return q.collection.Search(ctx, q.vector, q.options)
}

// Async runs the search in a goroutine. The channel delivers one result and is
// then closed; it need not be read.
func (q Query) Async(ctx context.Context) <-chan Result {
	out := make(chan Result, 1)
	go func() {
		defer close(out)
		hits, err := q.Do(ctx)
		out <- Result{hits, err}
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
	in := struct {
		Vector []float32 `json:"vector"`
		SearchOptions
	}{vector, opts}
	var out struct {
		Hits []Hit `json:"hits"`
	}
	err := c.client.do(ctx, http.MethodPost, c.path+"/search", in, &out)
	return out.Hits, err
}

// Flush seals recent writes and waits for their index.
func (c *Collection) Flush(ctx context.Context) error {
	return c.client.do(ctx, http.MethodPost, c.path+"/flush", nil, nil)
}

// Drop deletes the collection and its data.
func (c *Collection) Drop(ctx context.Context) error {
	return c.client.do(ctx, http.MethodDelete, c.path, nil, nil)
}
