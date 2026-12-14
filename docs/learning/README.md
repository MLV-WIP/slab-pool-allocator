# Learning path — ownership foundations

Stand-alone **learning articles** that walk core C++ ownership ideas using
**spallocator** as a concrete running example. These complement
[CONCEPTS.md](../CONCEPTS.md); they do not replace API or implementation
contracts.

**Framing:** production design first. Teaching is a byproduct of the same
choices — not a reason to weaken them. Each note is a longer-form article
(catchy title, hero diagram, teaching depth) — not a social-media post draft.

## Path

| # | Note | Principle |
|---|------|-----------|
| 00 | [Teach from a library you ship](L00-spallocator-prologue.md) | What this library is · how these notes use it |
| 01 | [Every allocate is a promise](L01-raii-pairing.md) | Object lifetime *is* resource lifetime |
| 02 | [One owner at a time](L02-unique-ownership.md) | At most one owner; move transfers |
| 03 | [Sharing isn’t free](L03-shared-ownership.md) | Shared responsibility + control block |
| 04 | [delete is just the default last rite](L04-custom-deleters.md) | Finalize then reclaim (policy) |
| 05 | [What must already be gone?](L05-exception-safety.md) | Strong guarantee for array factories |
| — | [Five steps off the raw-pointer happy path](R1-foundations-path.md) | How L01→L05 fit together |

Hero diagrams live under [assets/](assets/).

## How to read

1. Start with [L00](L00-spallocator-prologue.md) for context, then L01–L05.
2. Skim the hero SVG, then the article body.
3. Follow links into [CONCEPTS.md](../CONCEPTS.md) / [API.md](../API.md) for
   mechanics.
4. Prefer unique ownership until sharing is a real domain requirement.
