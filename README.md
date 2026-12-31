# libtcp

TCP sockets for Echo. Bind, connect, accept, and move bytes, with a deadline on every wait.

- `Listener`, `Stream`, `Address`
- IPv4, IPv6, and unix sockets
- a `Poller` (epoll, kqueue, wepoll)
- a buffered `Reader`, an `Outbox`, length-prefixed frames
- the client side of an HTTP/1.1 exchange: a request head out, an answer's head and body in, blocking or decoded in a reactor
- adopting a socket another library made, and releasing one back

## Installation

From your project directory:

```bash
epm add echolang/libtcp
```

That writes a `#[requires:]` line and vendors the sources. The C shim travels with the module, so you never write a `#[cc:]` yourself.

darwin, linux, and windows, matching Echo's prebuilts. Windows is Winsock, with readiness from the wepoll copy under `c/wepoll/`.

## Quick start

Bind, connect, accept, write, read:

```echo
tcp::Listener $l = guard tcp::Listener::bind(tcp::Address(loopback: 0)) else ($e) {
    die("listen: {$e}");
}

tcp::Stream $client = guard tcp::Stream::connect($l->local, tcp::Deadline(ms: 1000)) else ($e) {
    die("connect: {$e}");
}

tcp::Stream? $maybe = guard $l->accept(tcp::Deadline(ms: 1000)) else ($e) {
    die("accept: {$e}");
}
tcp::Stream $server = guard $maybe else {
    die('no client');
}

guard $client->write('hello', tcp::Deadline(ms: 1000)) else ($e) {
    die("write: {$e}");
}

string $buf = '';
guard $server->read($buf, 5, tcp::Deadline(ms: 1000)) else ($e) {
    die("read: {$e}");
}

echo $buf;
```

Port `0` is ephemeral. `$l->local->port` is the one the OS picked.

`accept` and `read` returning null means the deadline passed with nothing. That is not an error. Nothing was lost. Call again.

`Stream::pair($by)` is this setup without the listener left around: two ends of one loopback connection, for tests.

The poller shape lives in `examples/reactor/`.

## Addresses

A listener and a connect take an `Address`. Names come in through `resolve`, a call of its own, so it can be made once, on another thread, or not at all.

```echo
tcp::Address $loop = tcp::Address(loopback: 8080);          // 127.0.0.1
tcp::Address $v6   = tcp::Address(loopback: 8080, .v6);     // ::1
tcp::Address $all  = tcp::Address(any: 8080);               // 0.0.0.0
tcp::Address $sock = tcp::Address(unix: '/tmp/app.sock');
```

`Address::parse` is numeric, no DNS: `'127.0.0.1:80'`, `'[::1]:80'`, `'unix:/tmp/app.sock'`. An IPv6 address without brackets is refused, not split at its last colon: `1::2:3` is an address of its own, not `[1::2]:3`. IPv4 shorthands (`127.1`, `2130706433`) are `.invalid`. `"{$a}"` prints the same forms, and `parse` reads them back.

An empty host is refused. If you mean every interface, write `0.0.0.0` or `::`.

```echo
array<tcp::Address> $addrs = guard tcp::resolve('example.com', 443, tcp::Deadline(ms: 2000)) else ($e) {
    die("{$e}");
}
```

The lookup runs `getaddrinfo` on a thread of its own, so the deadline holds however slow DNS is. `tcp::Deadline::never()` waits as long as it takes. A lookup that outlives its deadline finishes on its thread and the answer is dropped. `Lookup::start` is the same thing when you want to poll for it, or have a `Poller` woken when it is in (`start($host, $port, notify: $poller)`). A numeric host starts no thread. At most 64 lookups run at once; past that, `start` fails.

## Deadlines

One deadline flows through every step of a composed call: each resolved address of a connect, the prefix and body of a frame. The whole call is bounded, not each step.

```echo
tcp::Deadline $by = tcp::Deadline(ms: 1000);
```

`Deadline(after: $span)` is the same idea from a `time::duration`. A duration converts implicitly, so `connect($addr, time::duration::secs(1))` is a deadline too. `never()` waits as long as it takes. `now()` looks once and does not wait.

`earlier` takes whichever of two passes first. `remaining` is the time left, zero once passed, null for `never()`.

## Listen and accept

`bind` takes an address, or a host and a port. The host form resolves for listening, before its deadline, and binds the first address that takes. A numeric host needs no lookup.

```echo
tcp::Listener $l = guard tcp::Listener::bind(tcp::Address(loopback: 0)) else ($e) {
    die("{$e}");
}

tcp::Listener $l = guard tcp::Listener::bind(host: '127.0.0.1', 8080, tcp::Deadline(ms: 2000)) else ($e) {
    die("{$e}");
}
```

`accept($by)` waits for a connection, or returns null if nobody connected in time. `tryAccept` is the same with no wait, for a reactor. A connection the peer reset before it could be set up is skipped, not reported.

`close` is safe from any thread. An accept blocked on the listener wakes with `.closed`, and the port is free as soon as no call is inside.

`ListenOptions` is plain data, applied at bind:

- `backlog` 128: how many finished handshakes may wait for an accept
- `reusePort` off: several listeners on the same port, POSIX only (`SO_REUSEPORT`)
- `dualStack` off: a listener takes the family it was given. On, an IPv6 `::` listener takes IPv4 too
- `accepted`: the `StreamOptions` every accepted stream starts with

## Connect

One address, before the deadline:

```echo
tcp::Stream $s = guard tcp::Stream::connect($addr, tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
}
```

A host name resolves and connects to whichever of its addresses answers first, all before the one deadline. The addresses race Happy Eyeballs style (RFC 8305): the families take turns, a new attempt starts every 250ms (or as soon as the latest fails) while the earlier ones keep going, so one address that drops packets cannot use up the deadline. A failure is the last attempt's.

```echo
tcp::Stream $s = guard tcp::Stream::connect(host: 'example.com', 443, tcp::Deadline(ms: 5000)) else ($e) {
    die("{$e}");
}
```

For a reactor, `Stream::start` does not wait. Register the `Connecting` with a `Poller` for `.write`, and call `tryFinish` when it reports. On success the handle belongs to the stream, and a registration with a poller carries over: `modify` it with the stream from here on. A failure leaves the handle here for `close`, after the poller has let go of it.

```echo
tcp::Connecting $c = guard tcp::Stream::start($addr) else ($e) {
    die("{$e}");
}
guard $poller->add($c, 1, .write, .oneshot) else ($e) {
    die("{$e}");
}
```

A connect needs a port 1..65535. Port 0 is `.invalid`.

`StreamOptions.local` binds the socket to a local address before it connects: one interface of several, or the source address a firewall expects. Port `0` lets the system pick, and on Linux it picks at the connect (`IP_BIND_ADDRESS_NO_PORT`), so connections to different destinations can share a local port. It has to be the family connected to, and never a unix socket (`.invalid`). A connect by host name tries only the addresses of its family. With a port of its own, it tries them one at a time instead of racing them, since two attempts cannot bind one port at once.

```echo
tcp::StreamOptions $opt = tcp::StreamOptions();
$opt->local = tcp::Address(loopback: 0);
```

## Adopt and release

A socket another library accepted can become a `Stream`, and a stream can give its descriptor back. A server that answers some connections itself and hands others to a reactor moves them across this way.

```echo
tcp::Stream $s = guard tcp::Stream::adopt(fd: $fd) else ($e) {
    die("{$e}");   // the descriptor is closed already
}

// later: back to the code that expects a blocking socket
int64 $fd = guard $s->release(blocking: true) else ($e) {
    die("{$e}");
}
```

`adopt(fd:)` takes the descriptor over whatever state it is in. It is made non-blocking and kept from child processes like every socket libtcp opens (SIGPIPE-free on macOS), both endpoints are read from the OS, and the options are applied. From then on the stream closes it. A failure closes it too.

`release` hands the descriptor back open. The stream is closed for every call after it, and the descriptor is the caller's to close. It stays non-blocking unless `blocking: true` asks otherwise. A stream already closed is `.closed`, and one with another call inside is `.invalid`: release from the one thread that drives it. Every `Poller` watching it lets go of the descriptor first, so none goes on reporting it to the new owner. Take the bytes a `Reader` read ahead with `rest()`.

## Read and write

`read` appends at most `$most` bytes onto `$into`: how many arrived, or null when the deadline passed with nothing. `.eof` once the peer has closed. The read after the last byte is the eof, not the one that took it.

`write` sends every byte before the deadline, so a peer that reads a byte at a time cannot hold the writer past it. `write($head, $body)` is one gathered write, neither copied, one packet when they fit.

```echo
guard $s->write('hello', tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
}

string $buf = '';
usize? $n = guard $s->read($buf, 4096, tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
}
```

A write `.timeout` leaves an unknown part sent and breaks the write side. Every later write is `.broken`. That is the catch: you cannot know how much the peer saw.

`tryRead` and `tryWrite` never wait. A partial `tryWrite` is normal; the reactor keeps the offset (`$from`). `tryWrite($head, $body, $from)` counts across both, so one offset covers the pair.

`readExactly` and `readAll` sit on any `Source`. Bytes that did arrive stay in `$into` even when the call fails.

## Shutdown and close

`shutdown(.write)` is a half-close: the peer reads the end of the stream while this side can still read. A read after `.read` or `.both` answers `.closed`, and so does a write after `.write` or `.both`. Asking again is not an error.

The read side is this stream's alone. The peer is not told. Bytes it still sends wait unread. A `close` with them there is a reset, and a reset can destroy the reply the peer has not read yet.

`finish($by)` shuts the write side, drains whatever the peer still sends until it closes too or the deadline passes, then closes. Use it when the peer might still be reading.

`close` from any thread wakes every call blocked on the stream with `.closed`. The descriptor is released once the last of them has left. `Stream` is `#[atomic]`: an accept thread can hand it to the thread that serves it, and one thread may read while another writes.

## Unix sockets

A path on this machine instead of an address and a port. Local Postgres, MySQL, Redis.

```echo
tcp::Listener $l = guard tcp::Listener::bind(tcp::Address(unix: '/tmp/app.sock')) else ($e) {
    die("{$e}");
}
```

The socket file is made at bind and removed when the listener is released. A file left by a listener that is gone (the process died) is replaced: one that nothing answers on is stale. A live listener on the path stays `.addressInUse`, and a file that is not a socket is never touched.

A path that is empty, holds a NUL, or is longer than the platform takes (103 bytes on macOS, 107 on Linux and Windows) is `.invalid`.

## Options

`StreamOptions` is applied when a stream is connected, accepted or adopted. Fields with defaults, set by assignment.

```echo
tcp::StreamOptions $opt = tcp::StreamOptions();
$opt->keepAlive = time::duration::secs(30);
$opt->sendBuffer = 256 * 1024;
```

`noDelay` is on: request and reply traffic should never wait for a delayed ACK. `keepAlive` is off. Kernel buffer sizes of `0` keep the system's choice.

Unix sockets skip no-delay and keepalive. Setting them on the stream after the fact is `.invalid`: a unix peer cannot vanish without the kernel knowing, and there is no Nagle delay to turn off.

## Errors

The cases are what a caller branches on. `"{$e}"` is the sentence. `name()` is the case without a match: `'eof'`, `'reset'`, and so on.

| Case | Means |
|---|---|
| `eof` | the peer closed cleanly, and more was wanted |
| `timeout` | a connect, a write, a lookup or a `readExactly` ran out of time |
| `closed` | this side closed the handle, or shut that direction |
| `broken` | an earlier write failed partway |
| `refused` | nothing listens at the address |
| `reset` | the peer reset the connection, or it died another way |
| `unreachable` | no route to the host or its network |
| `addressInUse` | the address is already taken |
| `addressNotAvailable` | the address is not one of this machine's |
| `denied` | the system does not allow it: a port below 1024, a path this user may not use |
| `tooManyFiles` | the process or the system is out of descriptors |
| `resolve` | the host name did not resolve |
| `invalid` | a port out of range, an empty host, an address that does not parse |
| `os` | anything else, with the OS sentence |
| `tooLarge` | more bytes than a limit allows: a reader's `max`, an outbox's `limit`, a `readAll` past its `max` |
| `unsupported` | the kernel cannot send this file straight from the disk: read it and write it |
| `layer` | a layer over the connection failed, a TLS handshake say |

`gone()` is eof or reset: nothing more will come, and nothing sent will reach it. `sys()` is the failed system call behind the cases that carry one.

Nothing-yet is never an error. A read or an accept that ran out of time hands back null, and so does a try call that would have had to wait.

## Poller

A reactor that serves many connections from one thread: register streams and listeners, wait for some to be ready, then call their try methods until they answer null. epoll on Linux, kqueue on macOS, wepoll on Windows.

Level or oneshot, never edge-triggered. Windows has no edge mode, so the portable surface does not either. A handle registered with a poller is driven with the try calls only.

```echo
tcp::Poller $poller = guard tcp::Poller::open() else ($e) {
    die("{$e}");
}

guard $poller->add($listener, 0, .read) else ($e) {
    die("{$e}");
}

array<tcp::Event> $events = array<tcp::Event>();
guard $poller->wait($events, tcp::Deadline::never()) else ($e) {
    die("{$e}");
}
```

Keep one `$events` across waits. Its room is reused, so a wait allocates nothing after the first. Still empty means the deadline passed.

`Event` carries the token you registered with: `readable()`, `writable()`, `hangup()`, `error()`. `woken()` is another thread calling `Poller::wake`. Several wakes before a wait sees them are one wake.

`modify` changes interest, or arms a oneshot registration again. Remove a source before closing it. Removing a closed source is `.closed`: the OS dropped its registration with the handle, and the number may belong to another socket by now.

`Stream`, `Listener`, and `Connecting` are `Pollable`. Token `0xFFFFFFFFFFFFFFFF` is the poller's own and is refused.

`Waker` is the piece a poller is woken with, and it works on its own too: a timed wait across threads, which the standard library's `condition` does not have. One thread calls `wait($by)`, true once signalled and false when the deadline passed first, another `wake()`. A wake stays until `reset()`, so one that comes before the wait is not lost.

## Outbox

The bytes a reactor owes one connection. A try write takes what the socket has room for, and the rest waits here until the stream reports writable again.

```echo
tcp::Outbox $out = tcp::Outbox();
guard $out->push('hello') else ($e) {
    die("{$e}");   // .tooLarge: the bytes owed would pass the limit
}
guard $out->flush($stream) else ($e) {
    die("{$e}");
}

tcp::Interest? $want = $out->interest($stream, reading: true);
```

The default limit is 16 MiB. A push that would pass it is `.tooLarge`, with nothing queued.

`interest` is `.read` while reading and nothing is owed, `.write` or `.both` while bytes are owed, null once the connection is done. The stream has the last word (`Pollable::needs`), so a layer over a socket can ask for more than the caller named.

## Reader

A buffered reader for any wire format: a line protocol, a length in a header, or both. The core is free of I/O (`feed` bytes in, `take` and `until` out), so it also parses bytes that come from somewhere else.

```echo
tcp::Reader $r = tcp::Reader(max: 65536);

string? $line = guard $r->until($stream, "\n", tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
}

string $header = guard $r->peek(4) else {
    // not four bytes yet
    return;
};
uint32 $n = tcp::wire::be32($header);
string? $body = guard $r->exactly($stream, $n as usize, tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
};
```

`exactly` and `until` with a source and a deadline wait. `tryExactly` and `tryUntil` take a source and never wait: a reactor calls them until they answer null. `exactly($n)` and `until($delim)` alone read only what is buffered already. Bytes read past a message stay buffered for the next one. `rest()` hands them over whole, to a TLS layer after a plaintext start.

`window` is the same bytes as `peek`, without a copy. Valid until the reader next reads, skips, or takes.

`max` (default 1 MiB) is the longest message held. A larger one is `.tooLarge` before it is read, so a peer cannot make a reader grow without end.

## Frames

Length-prefixed messages: a uint32 big-endian byte count, then that many bytes. The encoding is pure; `Reader` and `write` move frames over any `Source` and `Sink`.

```echo
guard tcp::frame::write($stream, 'hello', tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
}

tcp::frame::Reader $frames = tcp::frame::Reader(max: 65536, idle: time::duration::secs(30));
string? $body = guard $frames->read($stream, tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
};
```

Prefix and body go in one gathered write, neither copied. `frame::push($out, $body)` queues the same pair on an `Outbox`. A body past `frame::MAX` (what a 4-byte prefix can announce) is `.tooLarge`, with nothing sent.

`frame::Reader::tryRead` is the reactor form: call it until it answers null, then wait on the poller. Frames that arrived with the peer's close still come out first, then `.end`, or `.truncated` when the close cut a frame short.

`$idle` ends a conversation that delivers no whole frame for that long. Bytes trickling in do not count, so a peer that sends one byte a minute is still idle. `read` answers `.idle` itself. A reactor waits no later than its readers' earliest `idleAt()`, and a frame already in the socket still beats the limit.

A prefix over `max` is `.tooLarge` before any body is buffered. Text that is not a frame lands here: `GET ` reads as over a gigabyte.

`frame::Error::end` is the peer closing between frames, the clean end of a conversation. That is not `tcp::Error::closed`, which is this side closing. `transport` keeps the connection's error whole. `"{$e}"` and `name()` work the same way (`'transport:reset'`).

## HTTP/1.1 client

The client side of one HTTP/1.1 exchange, over any `Source` and `Sink`: write a request head, read the answer's head, then its body. A proxy that has to speak to an upstream itself (a WebSocket handshake, say) needs exactly this much.

```echo
tcp::http1::Head $h = tcp::http1::Head('GET', '/ws');
$h->add('Host', 'app.internal');
$h->add('Connection', 'Upgrade');
$h->add('Upgrade', 'websocket');
guard tcp::http1::send($stream, $h, '', tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
}

tcp::Reader $in = tcp::Reader(max: 65536);
tcp::http1::Decoder $dec = tcp::http1::Decoder(method: 'GET');   // the request's method
tcp::http1::Answer $a = guard tcp::http1::answer($stream, $in, $dec, tcp::Deadline(ms: 5000)) else ($e) {
    die("{$e}");
}
if ($a->status == 101 && $a->has('Upgrade', 'websocket')) {
    string $early = $in->rest();
    // the connection is the new protocol's now, starting with $early
}
string $body = guard tcp::http1::body($stream, $in, $dec, max: 1 << 20, tcp::Deadline(ms: 5000)) else ($e) {
    die("{$e}");
}
```

`Head` writes the request line and the fields in the order they were added, and nothing else: not `Host`, and not a body's `Content-Length`. A method or field name that is not a token, or a target or value with a CR, LF or NUL, is `.invalid` before a byte goes out, so a value cannot smuggle in a second request.

`answer` reads past interim 1xx answers to the final one, or to a `101`. The reader's `max` caps the head. Bytes past the head stay in the reader: after a `101`, `rest()` is the start of the protocol switched to. `parse` is the same reading for a head you already have.

`body` reads the rest by the framing the head says (`Answer::framing`): none for 1xx, 204 and 304, chunked when the last transfer coding is, `Content-Length`, or up to the close. Chunks come out decoded and trailers are dropped. `$max` caps the body (`.tooLarge`), the reader's `max` caps the trailers, and a close partway through is `.truncated`. The answer to a HEAD and a 2xx to a CONNECT have none: the decoder knows the method.

A send that fails is `.transport`, a passed deadline too (`'transport:timeout'`): `.timeout` is always an answer that did not come. `gone()` and `cause()` work as they do on a frame error.

These calls wait. Bytes past a body stay in the reader, so a connection can carry the next request when `$dec->reusable()` says so: take a new decoder for it. A reactor drives the `Decoder` itself.

### Decoder

What `answer` and `body` drive, for a reactor to drive itself: the answer decoded as its bytes arrive. It never reads a socket and never waits: fill a `Reader` with `tryFill` when the poller says readable, then ask the decoder what those bytes complete.

```echo
tcp::http1::Decoder $dec = tcp::http1::Decoder(method: 'GET');   // the request's method

// each time the stream is readable
result<usize?, tcp::Error> $got = $in->tryFill($stream);       // .eof: guard $dec->eof()
tcp::http1::Answer? $a = guard $dec->head($in) else ($e) {
    die("{$e}");
}
if ($a != null) {
    usize $n = guard $dec->body($in, $out, 65536) else ($e) {
        die("{$e}");
    }
}
if ($dec->done() && $dec->reusable() && $in->buffered() == 0) {
    // the next request may go on this connection
}
```

`head` returns null until the whole head is buffered, then the answer, reading past interim 1xx answers but a `101`. `body` appends at most `$most` decoded bytes onto `$out` and says how many; 0 means more bytes are needed, or the body is over (`done`). Chunk sizes, extensions and trailers are taken off. Fed a byte at a time or a megabyte at once, the outcome is the same.

The answer to a HEAD, a 1xx, a 204, a 304, a `101` and a 2xx to a CONNECT have no body. After a `101` the bytes in the reader are the new protocol's, and after a 2xx to a CONNECT they are the tunnel's: neither connection is `reusable`. `eof` ends a body that runs to the close, and is `.truncated` for a head or a body by length or chunks that stopped short. Lengths that disagree are `.malformed`.

Nothing past the answer is consumed: the reader keeps it for the next one. `reusable` is true once the answer is done, did not run to the close, was not a `101`, and the peer did not say `Connection: close` (an HTTP/1.0 peer has to say `keep-alive`). An answer with both a `Transfer-Encoding` and a `Content-Length`, or a `Transfer-Encoding` from an HTTP/1.0 peer, is decoded but not `reusable`: something in between may see it end elsewhere. One decoder per request.

`reusable` does not look at the reader. Unless you pipeline, bytes left in it after the answer were never asked for, and the next request would take them for its own answer. Close the connection then, and also when an idle one turns readable.

## Datagrams

`Datagram` is a UDP socket: messages that arrive whole, twice, late or never.

```echo
tcp::Datagram $d = guard tcp::Datagram::bind(tcp::Address(any: 5353), shared: true);
guard $d->join($group);
guard $d->send($question, to: $group, tcp::Deadline(ms: 100));

string $answer = '';
tcp::Address? $from = guard $d->receive($answer, tcp::Deadline(ms: 500));
```

`receive` replaces what the string held, and null means nobody wrote before the deadline. `join` takes an IPv4 multicast group, and with `through:` the address of the interface to use. `shared` lets other sockets of the machine have the same port. `close` is safe from any thread but wakes nobody: a waiting `receive` answers `.closed` when its deadline passes.

## Wire

Fixed-width integers as wire protocols lay them out, read at an offset of a string and appended onto one. Big-endian is network order (frames, Postgres). Little-endian is MySQL and most game protocols. `le24` is MySQL's packet length.

A read expects the bytes to be there. Check `size()` or a reader's `buffered()` first. One past the end stops the program, in a release build too.

```echo
uint32 $n = tcp::wire::be32($bytes, 0);
tcp::wire::putBe32($out, $n);
```

## Source and Sink

`Stream` is a `Source` and a `Sink`. The layers above it (frames today, a test double, TLS tomorrow) take those interfaces, not one concrete socket. `Pollable::needs` is the matching hook for a poller: a plain socket answers what you asked; a layer over one may need write readiness to flush ciphertext a read produced. `Pollable::watched` and `unwatched` tell a source which pollers watch it; their default does nothing, and only an owner that can hand its handle away open (`Stream::release`) needs them.

There is no TLS in this module, and no HTTP server. The seams are there so a layer can sit on a stream without the stream knowing. TLS is [libtls](https://github.com/echolang/libtls), the server is [libhttp](https://github.com/echolang/libhttp).

## Link and Acceptor

A `Link` is one connection, whatever carries its bytes: a plain `Stream`, or a TLS session over one. It has everything `Source`, `Sink` and `Pollable` ask for, plus `shutdown`, `finish`, `close` and `remote`. Hold a `Link` and your server works over both.

```echo
tcp::Link $link = $stream;

guard $poller->add(link: $link, 1, $link->needs(.read) ?? .read, .oneshot);
```

`Reader`, `Outbox`, frames and `http1` take a `Source` or a `Sink`, and an Echo interface cannot extend another, so a `Link` is not one by itself. `Linked` makes it one:

```echo
tcp::Linked $io = tcp::Linked($link);
string? $line = guard $in->until($io, "\n", tcp::Deadline(ms: 1000)) else ($e) {
    die("{$e}");
}
```

It keeps nothing of its own, so make one where you need it. It is a `Pollable` too.

What a layer adds, and what a plain stream answers:

- **`tryHandshake`** goes as far as it can without waiting, and is true once it is done. A plain stream is done from the start.
- **`buffered`** is true when a read has bytes that came off the socket already. No poller reports those, so read until null before you wait. A plain stream never has any.
- **`tryFlush`** is true once everything written is out. A plain stream holds nothing back.
- **`trySendFile($fd, $offset, $count)`** sends part of an open file, by the kernel on a plain stream. `.unsupported` means this file cannot go that way: read it and write it.
- **`wait($want, $by)`** waits for one connection without a poller.
- **`secure`** says whether it is encrypted.

A failure of the layer itself is `.layer`, with the reason.

An `Acceptor` makes a `Link` of an accepted `Stream`: `wrap` is where a TLS server goes.

`Poller::share($listener, $token)` watches one listener from several pollers. On Linux a new connection wakes one of them; elsewhere it wakes all, and the ones too late find nothing to accept.

## From 0.2 to 1.0

- `http1::answer` and `http1::body` take a `Decoder` made with the request's method, one per request. `body` takes it in place of the `Answer`. Lengths that disagree now fail in `answer`, not in `body`.
- `Reader::pullExactly` and `pullUntil` are `tryExactly` and `tryUntil`, and `frame::Reader::pull` is `tryRead`: every call that never waits starts with `try`.
- `resolve($host, $port)` is gone. Give it a deadline, `tcp::Deadline::never()` for the old behaviour.
- `frame::Reader::idle()` is the field `$idle`.
- The fields of `http1::Answer` and `http1::Field` are `const`.
- An empty delimiter for `Reader::until` is `.invalid`. It used to stop a debug build, and find empty messages for ever in a release build.
- `message()` is gone from `tcp::Error`, `frame::Error` and `http1::Error`. Write `"{$e}"`.
- `Error` has two more cases, `denied` and `addressNotAvailable`, which used to be `os`. A `match` without an `else` needs both.
- `Listener::bind(host:, $port)` takes a deadline before its options: the lookup is bounded now.
- `Waker::wait` answers a `result<bool, Error>`: a wait that failed is no longer a timeout.
- `http1::Decoder` always takes its `method:`. Without it, the answer to a HEAD waited for a body.
- `http1::body` labels its cap: `max: $max`.
- `http1::send` reports a passed deadline as `.transport(.timeout)`, not `.timeout`.
- `http1::Answer` starts with a `$version` (`http1::Version`), also in its constructor.
- `Address::with(port:)` leaves a unix address as it is, and `Address(any:)` and `Address(loopback:)` with `.unix` have port 0.
- New: `Error::ended()` is true for `eof`, `http1::Error` has `gone()` and `cause()`, and `Linked` takes a `Link` to a `Reader`, an `Outbox`, frames and `http1`.

## Working here

```bash
echoc test
echoc prove
echoc run -m examples/reactor
```

`echoc prove` checks the laws in `laws/`: facts that hold for every input, not only the ones a test picked. They cover the parts that are plain computation: wire integers read back as written, a frame never announces a cut length, nothing that passes as a token, a target or a field value holds a CR, LF or NUL, a port never wraps, a deadline never becomes a wait forever or a spin, and the gate's bits never run into each other. Sockets, pollers and what threads do to each other are the tests' job.

The example is a frame echo server on one thread: a `Poller`, `frame::Reader::tryRead`, an `Outbox`. It runs for a couple of seconds, then the main thread stops it with `Poller::wake`.

## License

MIT. Copyright Mario Döring, Boris Stock.
