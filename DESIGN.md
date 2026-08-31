# Design notes

Written as of M3 (the book/engine split and the arena). The numbers here come
from `make -C cpp bench` on Apple M5 (arm64), Apple clang 21, `-O3 -DNDEBUG`;
the commands to reproduce every one of them are in the README's methodology
section.

## The split: one event vocabulary, two producers

A matching engine and an exchange feed sound like different problems until you
write down what each one does to a book. The engine decides that an incoming
order trades with a resting one, or rests, or is cancelled. A feed like NASDAQ
TotalView-ITCH delivers the *outcome* of those same decisions, already made by
the exchange's engine: add this order with this id, execute shares of that
one, reduce, delete, replace. Same verbs, different author.

So the book (`orderbook.hpp`) speaks only that vocabulary:

    add_resting(id, side, price, qty)
    execute(id, qty) -> price
    reduce(id, qty)
    remove(id)
    replace(old_id, new_id, price, qty)

and refuses everything else — no id generation, no crossing logic, no policy.
`MatchingEngine` (`matching.hpp`) owns the policy: it assigns ids, walks the
opposite side while the incoming order crosses, and expresses every decision
through those five events. A feed consumer applies the same five events with
no engine at all, which is what makes an ITCH replay (M4) a client of the book
rather than a rewrite of it.

The old fused API could not say any of this. `submit_limit` couldn't rest an
order under an exchange-chosen id without matching it first; nothing could
execute shares of a *specific* resting order or reduce one in place. The split
is not an aesthetic preference — it is the smallest API that both producers
can share.

Refusal is part of the contract. A malformed event — unknown id, over-sized
execute, duplicate add — returns false/nullopt and leaves the book untouched.
The engine treats a refusal of its own event as impossible; a replay counts
one as a feed-integrity violation. Same book, different severity, decided by
the caller.

## The arena: orders as handles, FIFOs as links

Resting orders live in one `std::vector<Order>` pool. A freed slot is threaded
onto a free list through the `next` field the live struct already has, so the
pool never shrinks, allocation after warm-up never touches the heap, and an
order's address *index* — its handle — is stable for its whole life.

Handles are 32-bit indexes rather than pointers for one load-bearing reason:
the pool reallocates as it grows, and every pointer into it would dangle at
that moment. An index survives reallocation. (Half the size of a pointer is a
pleasant side effect; M5 decides whether it matters.)

Each price level chains its orders into an intrusive doubly-linked FIFO —
`prev`/`next` handles stored in the orders themselves, head and tail stored on
the level. Intrusive, because the links live inside memory the order already
owns: no per-node allocation, no separate list structure to keep consistent,
and unlinking is two handle writes.

Levels get the same arena treatment, for the same reason: an order names its
level through a handle (`Order::level`), and that name has to survive the
level pool growing. What stays in a plain sorted vector per side is only a
thin index — `(price, level handle)` pairs, best-first — so best-of-book is
reading `front()`, and finding a level is a binary search over 16-byte
entries.

`locate_` maps id → order handle. Every by-id event is therefore: one hash
lookup, one unlink. No level search, no queue walk.

## What each operation costs

    operation            before M3                 after M3
    best bid/ask         O(1)                      O(1)
    add at new level     O(log L + L) insert       O(log L + L) insert
    add at known level   O(log L)                  O(log L)
    execute at front     O(1)                      O(1)*
    cancel (by id)       O(log L + K) queue scan   O(1)*
    reduce / replace     (not expressible)         O(1)* / O(1)* + add

    L = live price levels, K = orders at one price.
    * plus O(log L + L) in the one case the order was the last on its level
      and the level's index entry has to go.

The starred case is the honest asterisk. It is O(L) on paper and invisible in
practice at realistic level counts — the cancel-scaling sweep in the benchmark
is the standing check, and lazy level reaping stays unimplemented until a
workload (M4's real ITCH depth) shows the asterisk costing something.

Measured, same seeded 2M-op workload before and after:

    cancel ns/op by orders-per-level     1     4    16    64   256   1024
    M2 baseline (deque + queue scan)   122   64    59    63    89    259
    M3 arena (hash + unlink)            44   23    16    14    16     23

The scan cost that climbed with queue depth is gone. Throughput on the mixed
workload roughly doubled (9.9 → 19.2 M ops/s mean-of-run), which was not the
goal — flat cancels were — but falls out of every fill and cancel skipping the
level search and the deque.

## What deliberately did not change

The JS engine (`engine.js`) still implements the fused submit/cancel API with
sorted arrays and plain queues. It exists to be read next to the browser demo
and to hold the C++ engine to the shared 12-case semantics, not to be fast.
The reference oracle (`reference.hpp`) gained the five events implemented as
full linear scans — obviously correct, never optimized, still sharing no code
with the engine.

## The feed handler (M4)

ITCH 5.0 is a stream of length-prefixed messages: 2 bytes of big-endian
length, then a payload whose first byte is the type. The reader walks the
prefixes and hands out `(pointer, length)` views into the mmap'd file — no
copies, no allocation, and unhandled message types cost exactly one length
read to skip. A truncated tail stops the walk and is reported; a handler that
rounds a corrupt file down to "done" cannot be trusted to count integrity
violations.

**Decoding is `memcpy` plus a byte swap, never `reinterpret_cast`.** The
tempting version — `*(const uint32_t*)(p + 20)` — is undefined behavior
twice over: the pointer is almost never suitably aligned, and reading bytes
that are not a `uint32_t` through a `uint32_t` lvalue violates strict
aliasing, which licenses the optimizer to reorder or delete the access. The
boring version costs nothing: `memcpy` into a stack integer compiles to the
same single load, and `__builtin_bswap32` to a single instruction. UBSan
enforces the discipline in CI.

**Stock locates are the day's own perfect hash.** The directory ('R')
assigns every symbol a dense 1-based index for the day, and every subsequent
message carries it, so "which book" is `books[locate]` — an array subscript.
Hashing symbol names on a 268M-message day would be paying for a lookup the
exchange already did.

**Integrity counters are assertions, not statistics.** The exchange matched
this stream before publishing it: every execute, cancel, delete and replace
refers to an order it knows is resting. So an unknown ref, an over-sized
event, a duplicate add or a truncated tail can only mean the parser or the
book is wrong, and the replay exits nonzero rather than printing them as
findings. Zero across the full day is the claim the repo makes; the counters
are what make it checkable.

**Two passes, one reader.** The parse-only pass decodes every handled field
into a checksum (so the compiler cannot hollow it out) and reports what
decoding costs by itself; it also warms the page cache, so the second,
parse+apply pass measures the book rather than the disk. The difference
between the two numbers is the price of maintaining every order book on the
market simultaneously.
