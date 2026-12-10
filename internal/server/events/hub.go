package events

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"log"
	"strconv"
	"sync"
	"time"
)

// Delivery policy of one event name.
//
//   - Interval: at most one event per Interval for each (name, key). The first event goes out at
//     once; later ones inside the interval are held and the newest of them goes out when the
//     interval ends (latest wins, nothing final is lost). Final events skip the wait and discard
//     the held one.
//   - PerSecond: at most this many events of the name in any second, over all keys; the rest are
//     dropped (used for `op`, whose losses the `batch` event covers).
//   - Coalesce: in a slow client's queue a newer event with the same name and key replaces the
//     queued one (the newer goes to the end, so ids stay increasing on the stream).
type policy struct {
	Interval  time.Duration
	PerSecond int
	Coalesce  bool
}

// The rates are those of docs/API.md section 2.
var policies = map[string]policy{
	NameJob:      {Interval: 250 * time.Millisecond, Coalesce: true}, // 4 per second per job
	NameOp:       {PerSecond: 10},
	NameBatch:    {Interval: time.Second, Coalesce: true},
	NamePlan:     {Interval: time.Second, Coalesce: true},
	NameRoot:     {Coalesce: true},
	NameCache:    {Interval: 2 * time.Second, Coalesce: true},
	NameBackup:   {Coalesce: true},
	NameImport:   {Interval: 500 * time.Millisecond, Coalesce: true}, // twice per second
	NameAssets:   {},
	NameFolders:  {Interval: time.Second, Coalesce: true},
	NameDevelop:  {Coalesce: true},
	NameSettings: {Coalesce: true},
}

// Defaults of Options.
const (
	DefaultMaxClients = 16 // docs/API.md 2: 503 unavailable beyond 16 streams
	DefaultQueueSize  = 256
	DefaultHeartbeat  = 15 * time.Second
)

// Errors of Subscribe.
var (
	ErrTooManyClients = errors.New("events: too many event streams")
	ErrClosed         = errors.New("events: hub is closed")
)

// Options tune a Hub. Zero values take the defaults.
type Options struct {
	MaxClients int                              // concurrent streams
	QueueSize  int                              // events queued per client before it is dropped
	Logf       func(format string, args ...any) // nil: log.Printf
}

// Hub fans events out to the connected clients. Publish never blocks on a client: each client
// has a bounded queue, coalesced per (name, key) where the policy allows, and a client whose
// queue still overflows is disconnected. Its browser reconnects and starts again from a fresh
// `hello` snapshot (there is no replay, docs/API.md 2).
type Hub struct {
	opts Options

	mu      sync.Mutex
	seq     uint64
	clients map[*Client]struct{}
	closed  bool
	slots   map[string]*slot // throttled (name, key) pairs
	recent  map[string][]time.Time
	now     func() time.Time
}

type slot struct {
	name    string
	last    time.Time
	pending *Event
	timer   *time.Timer
}

// NewHub returns a running hub.
func NewHub(opts Options) *Hub {
	if opts.MaxClients <= 0 {
		opts.MaxClients = DefaultMaxClients
	}
	if opts.QueueSize <= 0 {
		opts.QueueSize = DefaultQueueSize
	}
	if opts.Logf == nil {
		opts.Logf = log.Printf
	}
	return &Hub{
		opts:    opts,
		clients: map[*Client]struct{}{},
		slots:   map[string]*slot{},
		recent:  map[string][]time.Time{},
		now:     time.Now,
	}
}

// Publish sends an event to every client, subject to the policy of its name. It is safe for
// concurrent use and returns without waiting for any client.
func (h *Hub) Publish(e Event) {
	p, ok := policies[e.Name]
	if !ok || e.Name == NameHello {
		h.opts.Logf("events: dropping event with unknown name %q", e.Name)
		return
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return
	}
	now := h.now()
	switch {
	case p.PerSecond > 0:
		times := h.recent[e.Name]
		i := 0
		for i < len(times) && now.Sub(times[i]) >= time.Second {
			i++
		}
		times = times[i:]
		if len(times) >= p.PerSecond {
			h.recent[e.Name] = times
			return
		}
		h.recent[e.Name] = append(times, now)
		h.emitLocked(e, p)
	case p.Interval > 0:
		k := e.Name + "\x00" + e.Key
		s := h.slots[k]
		if e.Final {
			if s != nil {
				if s.timer != nil {
					s.timer.Stop()
				}
				delete(h.slots, k)
			}
			h.emitLocked(e, p)
			return
		}
		if s == nil || (s.pending == nil && now.Sub(s.last) >= p.Interval) {
			if s == nil {
				if len(h.slots) > 4096 {
					h.sweepLocked(now)
				}
				s = &slot{name: e.Name}
				h.slots[k] = s
			}
			s.last = now
			h.emitLocked(e, p)
			return
		}
		ev := e
		s.pending = &ev
		if s.timer == nil {
			wait := p.Interval - now.Sub(s.last)
			s.timer = time.AfterFunc(wait, func() { h.flushSlot(k, s) })
		}
	default:
		h.emitLocked(e, p)
	}
}

// flushSlot sends the event held for a throttled (name, key) when its interval has passed.
func (h *Hub) flushSlot(k string, s *slot) {
	h.mu.Lock()
	defer h.mu.Unlock()
	s.timer = nil
	if h.closed || h.slots[k] != s || s.pending == nil {
		return
	}
	e := *s.pending
	s.pending = nil
	s.last = h.now()
	h.emitLocked(e, policies[e.Name])
}

// sweepLocked forgets slots that hold nothing and whose interval has passed: they behave
// exactly like absent ones.
func (h *Hub) sweepLocked(now time.Time) {
	for k, s := range h.slots {
		if s.pending == nil && s.timer == nil && now.Sub(s.last) >= policies[s.name].Interval {
			delete(h.slots, k)
		}
	}
}

func (h *Hub) emitLocked(e Event, p policy) {
	data, err := json.Marshal(e.Data)
	if err != nil {
		h.opts.Logf("events: cannot encode %s event: %v", e.Name, err)
		return
	}
	h.seq++
	m := &Message{ID: h.seq, Name: e.Name, Data: data, key: e.Key, coalesce: p.Coalesce}
	for c := range h.clients {
		if !c.enqueue(m) {
			delete(h.clients, c) // overflowed or closed: it no longer counts against the limit
		}
	}
}

// Subscribe registers a new client. The returned id is the id of the client's `hello` event:
// every event queued to the client afterwards has a larger id. The caller must Close the client.
func (h *Hub) Subscribe() (c *Client, helloID uint64, err error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return nil, 0, ErrClosed
	}
	if len(h.clients) >= h.opts.MaxClients {
		return nil, 0, ErrTooManyClients
	}
	c = &Client{hub: h, max: h.opts.QueueSize, wake: make(chan struct{}, 1), done: make(chan struct{})}
	h.clients[c] = struct{}{}
	h.seq++
	return c, h.seq, nil
}

// Clients returns the number of connected clients.
func (h *Hub) Clients() int {
	h.mu.Lock()
	defer h.mu.Unlock()
	return len(h.clients)
}

// Close disconnects every client, drops held events and refuses new subscriptions. Streams end
// promptly, so an HTTP server shutdown does not wait for them.
func (h *Hub) Close() {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return
	}
	h.closed = true
	for _, s := range h.slots {
		if s.timer != nil {
			s.timer.Stop()
		}
	}
	h.slots = nil
	for c := range h.clients {
		c.shut("shutdown")
		delete(h.clients, c)
	}
}

func (h *Hub) remove(c *Client) {
	h.mu.Lock()
	delete(h.clients, c)
	h.mu.Unlock()
}

// Message is one event as it goes on the wire.
type Message struct {
	ID   uint64
	Name string
	Data []byte // single-line JSON

	key      string
	coalesce bool
}

// WriteTo writes the message in text/event-stream framing.
func (m *Message) WriteTo(w io.Writer) (int64, error) {
	b := make([]byte, 0, len(m.Data)+len(m.Name)+32)
	b = append(b, "id: "...)
	b = strconv.AppendUint(b, m.ID, 10)
	b = append(b, "\nevent: "...)
	b = append(b, m.Name...)
	b = append(b, "\ndata: "...)
	b = append(b, m.Data...)
	b = append(b, "\n\n"...)
	n, err := w.Write(b)
	return int64(n), err
}

// Client is one event stream.
type Client struct {
	hub  *Hub
	max  int
	wake chan struct{}
	done chan struct{}

	mu     sync.Mutex
	queue  []*Message
	closed bool
	reason string
}

// enqueue queues m and reports whether the client is still connected.
func (c *Client) enqueue(m *Message) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return false
	}
	if m.coalesce {
		for i, q := range c.queue {
			if q.Name == m.Name && q.key == m.key {
				copy(c.queue[i:], c.queue[i+1:])
				c.queue[len(c.queue)-1] = nil
				c.queue = c.queue[:len(c.queue)-1]
				break
			}
		}
	}
	if len(c.queue) >= c.max {
		c.shutLocked("overflow")
		return false
	}
	c.queue = append(c.queue, m)
	select {
	case c.wake <- struct{}{}:
	default:
	}
	return true
}

func (c *Client) shut(reason string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.shutLocked(reason)
}

func (c *Client) shutLocked(reason string) {
	if c.closed {
		return
	}
	c.closed = true
	c.reason = reason
	c.queue = nil
	close(c.done)
}

// Take removes and returns the queued messages, oldest first.
func (c *Client) Take() []*Message {
	c.mu.Lock()
	defer c.mu.Unlock()
	q := c.queue
	c.queue = nil
	return q
}

// Wake is signalled when messages are queued.
func (c *Client) Wake() <-chan struct{} { return c.wake }

// Done is closed when the client was disconnected by the hub (overflow or shutdown).
func (c *Client) Done() <-chan struct{} { return c.done }

// Reason says why the hub disconnected the client: "overflow", "shutdown" or "" (still
// connected, or closed by its owner).
func (c *Client) Reason() string {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.reason
}

// Close unsubscribes the client. It is safe to call more than once.
func (c *Client) Close() {
	c.hub.remove(c)
	c.mu.Lock()
	if !c.closed {
		c.closed = true
		c.queue = nil
		close(c.done)
	}
	c.mu.Unlock()
}

// StreamWriter is the HTTP side of a stream: Write buffers, Flush pushes to the network.
type StreamWriter interface {
	io.Writer
	Flush() error
}

// Stream writes the hello event, then the client's events and a ": hb" comment whenever
// heartbeat passes without an event, until ctx ends, the hub disconnects the client or a write
// fails. It does not Close the client.
func (c *Client) Stream(ctx context.Context, w StreamWriter, hello *Message, heartbeat time.Duration) error {
	if heartbeat <= 0 {
		heartbeat = DefaultHeartbeat
	}
	// retry: how long the browser waits before reconnecting after the stream ends.
	if _, err := io.WriteString(w, "retry: 2000\n\n"); err != nil {
		return err
	}
	if _, err := hello.WriteTo(w); err != nil {
		return err
	}
	if err := w.Flush(); err != nil {
		return err
	}
	timer := time.NewTimer(heartbeat)
	defer timer.Stop()
	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-c.done:
			return nil
		case <-timer.C:
			if _, err := io.WriteString(w, ": hb\n\n"); err != nil {
				return err
			}
			if err := w.Flush(); err != nil {
				return err
			}
			timer.Reset(heartbeat)
		case <-c.wake:
			msgs := c.Take()
			if len(msgs) == 0 {
				continue
			}
			for _, m := range msgs {
				if _, err := m.WriteTo(w); err != nil {
					return err
				}
			}
			if err := w.Flush(); err != nil {
				return err
			}
			if !timer.Stop() {
				select {
				case <-timer.C:
				default:
				}
			}
			timer.Reset(heartbeat)
		}
	}
}

// HelloData is the payload of the `hello` event that starts every stream.
type HelloData struct {
	API        int       `json:"api"`
	ServerTime time.Time `json:"server_time"`
	Status     any       `json:"status"` // the body of GET /api/status
	Jobs       any       `json:"jobs"`   // the queued and running jobs
}

// Hello builds the hello message with the id given by Subscribe.
func Hello(id uint64, d HelloData) (*Message, error) {
	d.ServerTime = UTC(d.ServerTime)
	data, err := json.Marshal(d)
	if err != nil {
		return nil, err
	}
	return &Message{ID: id, Name: NameHello, Data: data}, nil
}
