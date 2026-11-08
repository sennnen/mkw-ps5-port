# CPU performance: where the time goes and what was done

Measurements are on the dev Mac (M1, 8 GB) unless they say PS5. "Presents per second" is the
rate of `nvnQueuePresentTexture` calls in the main loop (the watchdog's per-10 s log and
`nvn-vk: present N` lines); start-up time is from launch to the first present.

## History

| Change | Mac presents/s | PS5 | Decision |
|---|---|---|---|
| Per-core scheduling, one shared condition variable | ~8-10 | start-up 60-110 s, presents every few s | D-025 |
| Per-thread wake-ups | ~68 | start-up ~20 s | D-030 |
| Function table as a hash table, inline caches at indirect call sites | ~96-108 (from ~78) | first present ~15 s, ~12-24 presents/s | D-033 |

## Indirect calls and jumps (D-033)

Every BLR, BR and PLT call in lifted code goes through the runtime to find the lifted function
for a guest address. The game makes many of them (virtual calls, function pointers, PLT stubs
through the GOT). The lookup used to be a binary search over ~224k entries, preceded by a
native-slot range check, and every transfer also asked `ft_is_runtime` (a second search).

Now:
- `runtime/functable.c`: one open-addressing hash table (linear probing, at most half full,
  Fibonacci hashing of `addr >> 2`) holds lifted functions, overrides and native slots. Runtime
  entries have bit 0 of the key set (lifted functions are 4-byte aligned), so one probe answers
  both "which function" and "is it runtime code". Lookups take no lock; the table only grows during
  boot (registration), and later inserts (native slots, overrides) use reserved room and publish
  the key last.
- `recomp/rt/cpu.h` (`RT_INLINE_CACHE`, defined by whole-module game builds): each indirect call
  site keeps a pointer to the table entry it first resolved and calls the function directly while
  the target matches the entry's key. Only lifted functions are cached; runtime code, tracing
  (`MKW_TRACE`), statistics and the fatal message for a missing function stay on the slow path.
  An override installed later sets the entry's runtime bit, so cached sites miss and take the
  slow path. A filled cache is never rewritten (a site with several targets keeps its first and
  takes the slow path for the others), so cores do not fight over cache lines.
- Native call counts are per guest core (8 shards), not one shared counter per function.
- `MKW_INDIRECT_STATS=1`: counts indirect transfers per target; the watchdog prints the top 60.
- Test: `runtime-functable` (ctest): lookups, duplicates, overrides, runtime entries, the inline
  cache and the fatal message.

## Measurements

2026-11-08, Mac, `MKW_SECONDS=60`, two runs each, same lifted code apart from the macros, both
with `-DRT_STORE_WATCH` (the Mac debug build). Presents per 10 s from the watchdog lines:

| Build | 10-20 s | 20-30 s | 30-40 s | 40-50 s | first present |
|---|---|---|---|---|---|
| before (binary search, no caches), run 1 | 1201 | 720 | 840 | 720 | after 10 s |
| before, run 2 | 1201 | 720 | 840 | 720 | after 10 s |
| hash table + inline caches, run 1 | 1920 | 1200 | 1080 | 1080 | after 10 s |
| hash table + inline caches, run 2 | 1440 | 1080 | 960 | 960 | before 10 s |

Steady state (30-50 s): ~78 presents/s before, ~96-108 after (+25-40%). Counts are read at a
granularity of 120 presents (the backend logs every 120th).

Calls per 60 s that dominate the NVN boundary (baseline run): nvnCommandBufferBindTexture 40M,
nvnDeviceGetTextureHandle 40M, BindUniformBuffer 22M, nvnBufferGetAddress 16M, BindStorageBuffer
6.9M, DrawElementsInstanced 4.7M, BindVertexBuffer 4.0M. These are native calls through the
runtime (`runtime_call`): the next CPU candidates are making them cheaper (no lock, no
in_runtime bookkeeping for leaf natives) and the scheduler paths in the profiler output.

PS5, 2026-11-08 (title PPSA99203, draws off, 120 s): first present within 15 s; presents per 10 s
240 early in the main loop, 120 while the RomFS streams (~1.15 GB in 110 s); clean stop. No PS5
number for the build before D-033 exists in the same conditions.

Lesson: `nvnDeviceGetTimestampInNanoseconds` returning the recorded counter timestamps (instead
of 0) slowed the Mac from ~102 to ~72 presents/s: the game paces on the GPU time it sees.
