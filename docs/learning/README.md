# Learning path — ownership foundations

Short, stand-alone teaching notes that walk core C++ ownership ideas using
**spallocator** as a concrete running example. These complement
[CONCEPTS.md](../CONCEPTS.md); they do not replace API or implementation
contracts.

**Framing:** production design first. Teaching is a byproduct of the same
choices — not a reason to weaken them.

## Path

| # | Note | Principle |
|---|------|-----------|
| 00 | [L00 — Prologue](L00-spallocator-prologue.md) | What this library is · how these notes use it |
| 01 | [L01 — RAII pairing](L01-raii-pairing.md) | Object lifetime *is* resource lifetime |
| 02 | [L02 — Unique ownership](L02-unique-ownership.md) | At most one owner; move transfers |
| 03 | [L03 — Shared ownership](L03-shared-ownership.md) | Shared responsibility + control block |
| 04 | [L04 — Custom deleters](L04-custom-deleters.md) | Finalize then reclaim (policy) |
| 05 | [L05 — Exception safety](L05-exception-safety.md) | Strong guarantee for array factories |
| — | [Path overview](R1-foundations-path.md) | How L01→L05 fit together |

Hero diagrams live under [assets/](assets/).

## How to read

1. Start with [L00](L00-spallocator-prologue.md) for context, then L01–L05.
2. Skim the hero SVG, then the short note.
3. Follow links into [CONCEPTS.md](../CONCEPTS.md) / [API.md](../API.md) for
   mechanics.
4. Prefer unique ownership until sharing is a real domain requirement.
