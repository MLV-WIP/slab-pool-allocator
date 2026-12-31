# Name every layer — or you mix the design

![Composition & layout path overview](assets/R2-composition-layout-path.svg)

Pool is a domain. Slab is a layout strategy. Mixing the words mixes the design.

This path is a sequence through the composition stack. Each step names a layer
so debates stop collapsing levels.

| Step | Note | One-line |
|------|------|----------|
| 1 | [L06 — A pool is not a slab](L06-pool-vs-slab.md) | Two jobs: domain vs fixed-size recycling |
| 2 | [L07 — Fragmentation is a budget](L07-size-classes.md) | Size classes; reason in footprint |
| 3 | [L08 — Free shouldn’t ask the caller](L08-headers-beside-payload.md) | Header beside payload; O(1) free |
| 4 | [L09 — Alignment belongs in the allocation key](L09-alignment.md) | All engines install; default first-Block warm-start is class ≤16 |
| 5 | [L10 — Bitmaps beat freelist folklore](L10-freemap-slots.md) | SlotFreemap + next-fit + CTZ |

## How the path compounds

1. **Name the jobs** — Pool ≠ Slab; prose that merges them invents false debates.
2. **Budget the waste** — ladders are policy; footprint (user + header) is the key.
3. **Put truth where free can find it** — metadata beside the payload; density-first
   alternatives closed after A/B and complexity checks.
4. **Key on alignment** — all ladders install with the Pool; default first-Block
   prealloc warms class ≤16 / small rungs only; over-align small asks on purpose.
5. **Track free with bitmaps** — SlotFreemap + next-fit + count trailing zeros; freelist
   waits until a profile says scan dominates.

```text
Pool / Arena → Slab → Block → Slot
```

Ownership foundations (L01–L05, including L04a and L04b) sit on top of this stack. Composition mistakes
show up as “should we lock the pool?” meaning three different layers — or as
free that can’t recover size without asking the caller.

## Classic references (path sketch)

| Step | Anchor citations (most specific first) |
|------|------------------|
| L06 Pool ≠ Slab | Roy pool/arena chapters · CCS Item 5 · Stroustrup Resource Management · Meyers *Effective C++* Item 13 |
| L07 Size classes | Roy fragmentation · Meyers *Effective C++* Item 50 · Sutter *Exceptional C++* · Stroustrup *PPP* free-store |
| L08 Headers | Roy metadata placement · Meyers Item 50 · CCS Item 13 · Stroustrup Resource Management |
| L09 Alignment | Roy alignment contracts · Meyers Item 50 · CCS Item 70 · Stroustrup *Tour* objects/memory |
| L10 Freemap | Roy freelist vs bitmap · Sutter measure-first · Meyers Item 50 · Stroustrup Resource Management |

Details live on each note’s Classic references section.

## See also

- [Learning index](README.md)
- [L06](L06-pool-vs-slab.md) · [L07](L07-size-classes.md) · [L08](L08-headers-beside-payload.md) · [L09](L09-alignment.md) · [L10](L10-freemap-slots.md)
- [CONCEPTS.md — How this library composes them](../CONCEPTS.md#how-this-library-composes-them)
