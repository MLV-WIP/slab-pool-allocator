# A pool is not a slab — name both jobs

![Pool ≠ Slab — two jobs, one composition](assets/L06-pool-vs-slab.svg)

People say “slab pool” as one thing. Production code is clearer when those words
mean two jobs.

| Word | Job |
|------|-----|
| **Pool** | Lifetime / isolation / routing domain |
| **Slab** | Fixed-size slot recycling strategy *inside* that domain |

Either idea can exist without the other historically. Arena-style pools had no
slabs. Stand-alone slab allocators had no named lifetime domain. **spallocator**
composes both on purpose.

## Why the distinction pays rent

Debates collapse when you mix levels:

- “Should we lock the pool?” might mean routing, freemap work, or whole-domain
  isolation.
- “Is this an arena?” might mean **Arena** dispose / bulk reclaim, not “slabs
  are gone,” and not Pool (Pool is owners-first).
- Speeding up alloc/free of 64-byte objects is primarily a **slab** concern;
  naming “memory for this request handler” is primarily a **pool** concern.

Glossary discipline is teaching *and* engineering. If your README uses one
metaphor for three jobs, onboarding will invent a fourth.

## How spallocator composes them

```text
Pool / Arena → Slab → Block → Slot
```

| Layer | Role |
|-------|------|
| **Pool / Arena** | Public facades: lock-free routing by footprint + alignment, write/validate the allocation header, own the eager set of Slabs, `trim` / accounting |
| **Slab** | Per–alignment-ladder size-class engine (`Slab<Alignment, Lock>`): runtime `elem_size`, sharded Blocks, freemaps, growth, reclaim |
| **Block** | Mapped chunk + freemap + generation |
| **Slot** | Fixed cell; user pointer = slot base + header |

The backend Slab never interprets the pool header — clean division of labor.
Pool decides who may allocate and when the domain dies; Slab recycles fixed
cells.

## Takeaways

- Name the composition. Pool ≠ Slab — refuse to merge them in prose.
- Layout strategy is optional machinery *inside* a pool, not a synonym for one.
- Isolation (several Pools) and recycling (Slabs) solve different problems.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — Ch. 10 / pool and arena chapters:
  lifetime domains vs layout engines (pool as boundary, recycling as strategy).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 5 —
  boundaries and interfaces that match real responsibilities (don’t smuggle
  two jobs under one name).
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: name the
  abstraction that owns the resource policy.
- **Scott Meyers**, *Effective C++* Item 13 — resources owned by objects;
  composition of ownership boundaries (pool) vs storage machinery (slab).

## See also

- [CONCEPTS.md — What is a pool](../CONCEPTS.md#what-is-a-pool-and-why-use-one)
- [CONCEPTS.md — What is a slab](../CONCEPTS.md#what-is-a-slab-and-why-use-one)
- [CONCEPTS.md — How this library composes them](../CONCEPTS.md#how-this-library-composes-them)
- Next: [L07 — Fragmentation is a budget](L07-size-classes.md)
