package aster

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"math/big"
	"sort"
)

// Types of columns (server 1.9.0 or newer).
const (
	IntColumn       = "int"       // whole numbers of 64 bits
	FloatColumn     = "float"     // numbers of 64 bits
	BigNumberColumn = "bignumber" // exact decimals of up to 100 digits
	StringColumn    = "string"    // up to 256 characters
	TextColumn      = "text"      // up to 2,000 characters
	JSONColumn      = "json"      // any JSON up to 64 KiB
	SparseColumn    = "sparse"    // see Sparse
)

// Tokenizers say what a word is: letters and digits, whatever is between spaces, or
// like TokenizeWord and also found by how it begins, for search as you type.
const (
	TokenizeWord       = "word"
	TokenizeWhitespace = "whitespace"
	TokenizePrefix     = "prefix"
)

// StemEnglish is a Stemmer that finds "lamp" when the text says "lamps".
const StemEnglish = "english"

// EnglishStopwords stands for the built-in list in ColumnConfig.Stopwords.
const EnglishStopwords = "_english_"

// ColumnConfig is a column of a collection. Only Type is needed. With Search the words
// of a string or text are indexed for Match, and the settings below it say how.
// Those left out have the defaults of the server.
type ColumnConfig struct {
	Type   string `json:"type"`
	Search bool   `json:"search,omitempty"`

	Tokenizer string `json:"tokenizer,omitempty"` // TokenizeWord if empty
	Stemmer   string `json:"stemmer,omitempty"`   // none if empty
	// Stopwords are ignored: []string{aster.EnglishStopwords, "inc"}.
	Stopwords []string `json:"stopwords,omitempty"`
	// Lowercase and FoldAccents, which finds "café" as "cafe", are on unless they
	// are Ptr(false).
	Lowercase   *bool `json:"lowercase,omitempty"`
	FoldAccents *bool `json:"fold_accents,omitempty"`
	// Turkish makes I and İ the capitals of ı and i.
	Turkish bool `json:"turkish,omitempty"`
	// Words shorter or longer than this are ignored. The defaults are 1 and 40.
	MinLength int `json:"min_length,omitempty"`
	MaxLength int `json:"max_length,omitempty"`
	// How much of a word TokenizePrefix needs and indexes. The defaults are 2 and 12.
	MinPrefix int `json:"min_prefix,omitempty"`
	MaxPrefix int `json:"max_prefix,omitempty"`
	// K1 is how much repeated words count and B how much long texts are held back.
	// The defaults are 1.2 and 0.75.
	K1 *float64 `json:"k1,omitempty"`
	B  *float64 `json:"b,omitempty"`
}

// Ptr returns a pointer to v, for the optional fields of ColumnConfig.
func Ptr[T any](v T) *T { return &v }

// WithColumns gives the documents of a new collection typed values, by the name of
// the column (server 1.9.0 or newer). They are fixed once the collection exists.
//
//	client.CreateCollection(ctx, "shop", 384, aster.Cosine, aster.WithColumns(map[string]aster.ColumnConfig{
//		"title": {Type: aster.StringColumn, Search: true, Stemmer: aster.StemEnglish},
//		"price": {Type: aster.FloatColumn},
//	}))
func WithColumns(columns map[string]ColumnConfig) Setting { return fixed{"columns", columns} }

// Sparse is a sparse vector, weights by index: Sparse{17: 0.8, 4211: 0.3}. The server
// stores weights with 16 bits.
type Sparse map[uint32]float32

type sparseJSON struct {
	Indices []uint32  `json:"indices"`
	Values  []float32 `json:"values"`
}

// MarshalJSON writes the indices in order, and the values.
func (s Sparse) MarshalJSON() ([]byte, error) {
	out := sparseJSON{make([]uint32, 0, len(s)), make([]float32, len(s))}
	for i := range s {
		out.Indices = append(out.Indices, i)
	}
	sort.Slice(out.Indices, func(a, b int) bool { return out.Indices[a] < out.Indices[b] })
	for n, i := range out.Indices {
		out.Values[n] = s[i]
	}
	return json.Marshal(out)
}

// UnmarshalJSON reads what MarshalJSON writes.
func (s *Sparse) UnmarshalJSON(data []byte) error {
	var in *sparseJSON
	if err := json.Unmarshal(data, &in); err != nil {
		return err
	}
	if in == nil { // null
		*s = nil
		return nil
	}
	if in.Indices == nil || len(in.Indices) != len(in.Values) {
		return errors.New("aster: not a sparse vector")
	}
	*s = make(Sparse, len(in.Indices))
	for n, i := range in.Indices {
		(*s)[i] = in.Values[n]
	}
	return nil
}

// Columns are values by the name of the column, see Document.WithColumn. In those
// from the server, numbers are a json.Number, which keeps all digits, and bignumbers
// are strings. Int, Float, Text, Sparse and Decode return the type you want. All
// methods are safe on nil.
type Columns map[string]any

// MarshalJSON writes big numbers with all their digits.
func (c Columns) MarshalJSON() ([]byte, error) {
	if c == nil {
		return []byte("null"), nil
	}
	out := make(map[string]any, len(c))
	for name, value := range c {
		v, err := plain(value)
		if err != nil {
			return nil, fmt.Errorf("column %s: %w", name, err)
		}
		out[name] = v
	}
	return json.Marshal(out)
}

// plain makes strings of big numbers, which encoding/json would write in ways that the
// server does not read.
func plain(value any) (any, error) {
	switch v := value.(type) {
	case big.Int:
		return v.String(), nil
	case *big.Int:
		if v != nil {
			return v.String(), nil
		}
	case big.Rat:
		return plain(&v)
	case *big.Rat:
		if v != nil {
			digits, exact := v.FloatPrec()
			if !exact {
				return nil, fmt.Errorf("aster: %s has no exact decimal form", v)
			}
			return v.FloatString(digits), nil
		}
	case big.Float:
		return plain(&v)
	case *big.Float:
		if v != nil {
			if v.IsInf() {
				return nil, errors.New("aster: infinite number")
			}
			return v.Text('f', -1), nil
		}
	default:
		return value, nil
	}
	return nil, nil // a nil pointer
}

// All returns the values by the name of the column.
func (c *Columns) All() map[string]any {
	if c == nil {
		return nil
	}
	return *c
}

// Get returns a value, and whether there is one.
func (c *Columns) Get(name string) (any, bool) {
	value, ok := c.All()[name]
	return value, ok
}

// Int returns the value of an int column. It is false when there is none, or when it
// is not a whole number of 64 bits.
func (c *Columns) Int(name string) (int64, bool) { return as[int64](c, name) }

// Float returns a number, and whether there is one.
func (c *Columns) Float(name string) (float64, bool) { return as[float64](c, name) }

// Text returns a string, a text or the digits of a bignumber, and whether there is one.
func (c *Columns) Text(name string) (string, bool) { return as[string](c, name) }

// Sparse returns a sparse vector, and whether there is one.
func (c *Columns) Sparse(name string) (Sparse, bool) { return as[Sparse](c, name) }

func as[T any](c *Columns, name string) (T, bool) {
	var out T
	value, ok := c.Get(name)
	if !ok || value == nil {
		return out, false
	}
	if v, ok := value.(T); ok {
		return v, true
	}
	if err := (&Columns{name: value}).decode(name, &out); err != nil {
		var none T
		return none, false
	}
	return out, true
}

func (c *Columns) decode(name string, out any) error {
	value, err := plain((*c)[name])
	if err != nil {
		return err
	}
	data, err := json.Marshal(value)
	if err != nil {
		return err
	}
	return json.Unmarshal(data, out)
}

// Decode stores the values in a struct, as json.Unmarshal does. A *big.Rat takes
// bignumbers:
//
//	var product struct {
//		Title string
//		Price float64
//		Terms aster.Sparse
//	}
//	err := hit.Columns.Decode(&product)
func (c *Columns) Decode(out any) error {
	data, err := json.Marshal(Columns(c.All()))
	if err != nil {
		return err
	}
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.UseNumber()
	return dec.Decode(out)
}

// match is a search in a column.
type match struct {
	Column string   `json:"column"`
	Text   *string  `json:"text,omitempty"`
	Sparse *Sparse  `json:"sparse,omitempty"`
	Weight *float64 `json:"weight,omitempty"`
	All    bool     `json:"all,omitempty"`
}

// MatchOption tunes Match and MatchSparse.
type MatchOption func(*match)

// MatchWeight sets how much this search counts beside the others. The default is 1.
func MatchWeight(weight float64) MatchOption { return func(m *match) { m.Weight = &weight } }

// MatchAll finds only documents that have every word.
func MatchAll() MatchOption { return func(m *match) { m.All = true } }

// Match starts a search for the words of a text in a column with Search, instead of
// one near a vector (server 1.9.0 or newer).
//
//	shop.Match("title", "desk lamp", aster.MatchAll()).Do(ctx)
func (c *Collection) Match(column, text string, options ...MatchOption) Query {
	return Query{collection: c}.Match(column, text, options...)
}

// MatchSparse starts a search in a sparse column (server 1.9.0 or newer).
func (c *Collection) MatchSparse(column string, vector Sparse, options ...MatchOption) Query {
	return Query{collection: c}.MatchSparse(column, vector, options...)
}

// Match also searches the words of a text in a column. The results of all searches of
// a query are combined, see Fusion.
//
//	shop.Query(vector...).Match("title", "lamp", aster.MatchWeight(2)).Do(ctx)
func (q Query) Match(column, text string, options ...MatchOption) Query {
	return q.match(match{Column: column, Text: &text}, options)
}

// MatchSparse also searches a sparse column.
func (q Query) MatchSparse(column string, vector Sparse, options ...MatchOption) Query {
	return q.match(match{Column: column, Sparse: &vector}, options)
}

func (q Query) match(m match, options []MatchOption) Query {
	for _, o := range options {
		o(&m)
	}
	all := q.in.Match
	q.in.Match = append(all[:len(all):len(all)], m)
	return q
}

// VectorWeight sets how much the unnamed vector counts beside Match. The default is 1.
// Weight is for named ones.
func (q Query) VectorWeight(weight float64) Query {
	q.in.Weight = &weight
	return q
}

// Select sets the columns that hits have: Select("title", "price"), or Select("*") for
// all.
func (q Query) Select(columns ...string) Query {
	q.in.Columns = append([]string(nil), columns...)
	return q
}

// refined returns a copy with one more key of "refine".
func (q Query) refined(key string, value any) Query {
	refine := map[string]any{key: value}
	for k, v := range q.in.Refine {
		if k != key {
			refine[k] = v
		}
	}
	q.in.Refine = refine
	return q
}

// Candidates sets how many of the best Where, Sort, GroupBy and Aggregate look at, up
// to 10,000. Left out, the server looks further until enough remain.
func (q Query) Candidates(n int) Query { return q.refined("candidates", n) }

// Where keeps only documents that meet all of these conditions, and those of earlier
// calls:
//
//	q.Where(aster.Col("price").Lt(60), aster.Col("brand").In("acme", "other"))
func (q Query) Where(conditions ...Condition) Query {
	if len(conditions) == 0 {
		return q
	}
	return q.WhereAny(conditions)
}

// WhereAny keeps documents that meet all conditions of at least one of the lists, and
// those of earlier calls:
//
//	q.WhereAny(aster.And(aster.Col("brand").Eq("acme")),
//		aster.And(aster.Col("price").Lt(20), aster.Col("stock").Gt(0)))
func (q Query) WhereAny(alternatives ...[]Condition) Query {
	before, ok := q.in.Refine["where"].(where)
	if !ok {
		before = where{nil}
	}
	// (a or b) and (c or d) = ac or ad or bc or bd
	both := where{}
	for _, a := range before {
		for _, b := range alternatives {
			both = append(both, append(a[:len(a):len(a)], b...))
		}
	}
	return q.refined("where", both)
}

// Sort orders by columns instead of the score: Sort("price"), Sort("-price") for the
// highest first, Sort("brand", "score").
func (q Query) Sort(keys ...string) Query {
	return q.refined("sort", append([]string{}, keys...))
}

// GroupBy keeps only the best document of those with the same value, or as many as
// GroupSize says. TopK and Offset then count groups. Groups returns them.
func (q Query) GroupBy(column string) Query { return q.refined("group_by", column) }

// GroupSize sets how many documents GroupBy keeps of each group. The default is 1.
func (q Query) GroupSize(n int) Query { return q.refined("group_size", n) }

// Aggregate adds a number about every group, or about all candidates without GroupBy.
// Groups returns them under this name.
//
//	q.Aggregate("offers", aster.Count()).Aggregate("cheapest", aster.Col("price").Min())
func (q Query) Aggregate(name string, how Aggregation) Query {
	all := map[string]Aggregation{name: how}
	before, _ := q.in.Refine["aggregate"].(map[string]Aggregation)
	for n, a := range before {
		if n != name {
			all[n] = a
		}
	}
	return q.refined("aggregate", all)
}

// Group is what documents with the same value of the column in GroupBy have in common.
type Group struct {
	// Value of that column: a string, a json.Number, or nil for documents without
	// one and without GroupBy.
	Value any
	Hits  []Hit
	// Count is how many of the candidates are in the group, also those not in Hits.
	Count int64
	// Aggregates has the results of Aggregate by name, over all of them.
	Aggregates Columns
}

// Column is the name of a column, to make conditions for Where and numbers for
// Aggregate.
type Column struct{ name string }

// Col names a column: Col("price").Lt(60).
func Col(name string) Column { return Column{name} }

// Condition is what Where asks of a column. Make one with Col.
type Condition struct {
	column, op string
	value      any
}

// And returns the conditions as a list, for WhereAny.
func And(conditions ...Condition) []Condition { return conditions }

// Eq is met by this value. Eq(nil) is met by documents without one.
func (c Column) Eq(value any) Condition { return Condition{c.name, "eq", value} }

// Ne is met by all but this value. Ne(nil) is met by documents that have one,
// which the server does not tell for json and sparse columns.
func (c Column) Ne(value any) Condition { return Condition{c.name, "ne", value} }

// Lt is met by lower values.
func (c Column) Lt(value any) Condition { return Condition{c.name, "lt", value} }

// Lte is met by lower values and this one.
func (c Column) Lte(value any) Condition { return Condition{c.name, "lte", value} }

// Gt is met by higher values.
func (c Column) Gt(value any) Condition { return Condition{c.name, "gt", value} }

// Gte is met by higher values and this one.
func (c Column) Gte(value any) Condition { return Condition{c.name, "gte", value} }

// In is met by any of these values, and by none if there are none.
func (c Column) In(values ...any) Condition {
	return Condition{c.name, "in", append(list{}, values...)}
}

// NotIn is met by all but these values.
func (c Column) NotIn(values ...any) Condition {
	return Condition{c.name, "not_in", append(list{}, values...)}
}

// Prefix is met by strings and texts that begin with this.
func (c Column) Prefix(text string) Condition { return Condition{c.name, "prefix", text} }

// Contains is met by strings and texts with this somewhere.
func (c Column) Contains(text string) Condition { return Condition{c.name, "contains", text} }

// list has the values of In and NotIn.
type list []any

func (l list) MarshalJSON() ([]byte, error) {
	out := make([]any, len(l))
	for i, value := range l {
		v, err := plain(value)
		if err != nil {
			return nil, err
		}
		out[i] = v
	}
	return json.Marshal(out)
}

// where has alternatives, of which one must hold with all its conditions.
type where [][]Condition

// operators has the conditions on one column.
type operators map[string]any

// MarshalJSON writes Eq(nil) as null: json and sparse columns take nothing else.
func (o operators) MarshalJSON() ([]byte, error) {
	if value, ok := o["eq"]; ok && value == nil && len(o) == 1 {
		return []byte("null"), nil
	}
	return json.Marshal(map[string]any(o))
}

func (w where) MarshalJSON() ([]byte, error) {
	out := make([]map[string]operators, len(w))
	for i, conditions := range w {
		if len(conditions) == 0 {
			return nil, errors.New("aster: WhereAny with a list without conditions")
		}
		out[i] = map[string]operators{}
		for _, c := range conditions {
			ops := out[i][c.column]
			if ops == nil {
				ops = operators{}
				out[i][c.column] = ops
			}
			if _, twice := ops[c.op]; twice {
				return nil, fmt.Errorf("aster: two conditions %q for column %q; use In or NotIn", c.op, c.column)
			}
			value, err := plain(c.value)
			if err != nil {
				return nil, err
			}
			ops[c.op] = value
		}
	}
	switch len(out) {
	case 0: // the server would let everything through
		return nil, errors.New("aster: WhereAny without conditions")
	case 1:
		return json.Marshal(out[0])
	}
	return json.Marshal(out)
}

// Aggregation is a number about several documents. Make one with Count or Col.
type Aggregation struct{ function, column string }

// Count is the number of documents.
func Count() Aggregation { return Aggregation{function: "count"} }

// Count is the number of documents that have a value.
func (c Column) Count() Aggregation { return Aggregation{"count", c.name} }

// Min is the lowest value.
func (c Column) Min() Aggregation { return Aggregation{"min", c.name} }

// Max is the highest value.
func (c Column) Max() Aggregation { return Aggregation{"max", c.name} }

// Sum is the sum of the values.
func (c Column) Sum() Aggregation { return Aggregation{"sum", c.name} }

// Avg is the mean of the values.
func (c Column) Avg() Aggregation { return Aggregation{"avg", c.name} }

// MarshalJSON writes "count", or {"min": "price"}.
func (a Aggregation) MarshalJSON() ([]byte, error) {
	if a.column == "" {
		return json.Marshal(a.function)
	}
	return json.Marshal(map[string]string{a.function: a.column})
}
