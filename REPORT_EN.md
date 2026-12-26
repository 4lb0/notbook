# notbook — Performance Audit and Change Report (English)

Target: HP Mini 110-1000 (Intel Atom N270 1.6 GHz single-core/HT, 2 GB RAM,
mechanical HDD, Intel 945GM, 1024×600, Alpine `linux/386`, MuPDF + SDL2 +
SDL2_ttf, KMSDRM, OpenRC, SquashFS + tmpfs overlay, ext4 `/data`).

> Scope note: the actual HP Mini was not available for this audit. Application
> numbers were measured in an equivalent Linux/386 Docker environment with SDL
> `dummy` + software renderer, 23 bundled books, and clean `/run` state. They
> are valid for before/after comparisons in that environment, not absolute
> netbook timings. Real-hardware validation items are listed at the end.
>
> Note on notes: the notes feature was removed in commit `9390b22` ("quitar
> notas"). The current code has no notes implementation or note autosave path,
> and it was not reintroduced. README no longer documents notes shortcuts or
> `/data/notes` (the historical reference is kept in
> [ARQUITECTURA.md](ARQUITECTURA.md)).

## 1. Bottlenecks found

1. **Opening an EPUB reflowed the entire book on the UI thread.**
   `open_book()` called `fz_count_pages()`, which for MuPDF EPUB lays out every
   spine chapter, and `flatten_outline()` resolved every outline link, forcing
   layout of each target chapter too. This happened on every open, book switch,
   and return from library. Measured ~24.7 s for a 1,137-page book in the test
   environment and ~5.7 s for a 538-page book.
2. **Bookmark restoration always forced layout.**
   `fz_lookup_bookmark()` scanned/laid out chapters until it found the bookmark
   even when layout settings were unchanged. `save_progress()` also wrote
   `progress/<id>.json` and `last` with `fsync` on tmpfs on every page turn
   (~1.5 ms of syscall/CPU overhead per page).
3. **Full UI redraw on every key with avoidable work.**
   `fill_round_rect()` issued one `SDL_RenderFillRect` per row (hundreds of
   draw calls per frame); the sidebar was redrawn every frame despite being
   static; `text_width()` called `TTF_SizeUTF8()` shaping on every frame for
   already-cached labels. Warm library frame: ~160 ms in the test environment.
4. **Previous-page navigation re-rendered synchronously.**
   Only the next page was prefetched. Going back re-rendered the page (~43 ms)
   and discarded the prefetched next page. Each page also created/destroyed an
   SDL texture and a ~1 MB MuPDF pixmap.
5. **Blocking periodic persistence and full state rewrites.**
   With AC power, every 30 s the UI synchronously ran `notbook-flush`, which
   did `cp -a /run/notbook/. /data/state/` (rewriting unchanged covers/index)
   plus global `sync`, freezing the UI and waking/busy-ing the HDD. `fsync` was
   also called on `/run/notbook` files, which live on tmpfs.
6. **Boot blocked by optional work and avoidable HDD reads.**
   `notbook-data-mount` copied all of `/data/state` (including 23 covers and
   cache) into tmpfs before signalling ready, ran `notbook-import-usb` (which
   always called `sync`, even with no USB drive) and `notbook-wifi-off`
   (b43 interface wait + sleeps) synchronously. `inittab` waited for
   `openrc default` before starting the app. The initramfs walked all of
   `/sys` for `modalias` files and ran `modprobe -a` for every device on each
   boot (GPU, network, etc.).
7. **Needless idle polling/wakeups.**
   The main loop `stat()`-ed `/run/notbook/usb-imported` and `/data/books`
   (ext4/HDD) on every iteration with a 1 s timeout cap. `update_power_state()`
   forced `need_redraw=1` every 15 s even when nothing changed, redrawing the
   UI. `notbook-evmon` woke every 2 s and scanned 64 `/dev/input/event*` nodes
   every 4 s. `hdparm` policy ran synchronously through `system()`.
8. **Unbounded MuPDF cache.** `FZ_STORE_UNLIMITED` on a 2 GB machine could grow
   without limit.

## 2. Changes implemented

### EPUB opening, MuPDF layout and navigation (`src/main.c`, `src/seed.c`)

- **MuPDF native EPUB accelerator** (`fz_open_accelerated_document()` /
  `fz_save_accelerator()`): persists per-chapter page counts together with
  layout metrics and CSS checksum. With a valid accelerator,
  `fz_count_pages()` is instant and does not lay out the whole book. Stored as
  `cache/<id>.<fs>-<lh>-v1.accel` (one layout accelerator shared across themes;
  the CSS CRC32 field is patched in memory to the current theme on open, since
  theme colors do not affect layout). Legacy `-t0-` accelerator names are still
  accepted as fallback.
- **Resolved outline cache** (`cache/<id>.<fs>-<lh>-v1.outline`): stores titles,
  depth, and page numbers so `fz_resolve_link()` does not force layout of all
  chapters on every open. Empty outlines are cached too. Missing caches are
  generated once and saved under `/run/notbook/cache`.
- **Build-time layout cache in `seed.c`**: `make iso` precomputes accelerator +
  outline for all 23 bundled books with default settings (Sepia theme, 18 px,
  line-height 1.75), using the same rootfs fonts and CSS as the app. Output is
  installed in `/usr/share/notbook/cache`. Verified identical total pages,
  outline entries, and page-0 pixel hash versus an unaccelerated full layout.
  `scripts/build-iso.sh` now keys the seed cache on book metadata, `seed.c`,
  and rootfs font files.
- **Layout-signed progress**: `progress/<id>.json` now includes `fs`, `lh`, and
  `lv` (`LAYOUT_VERSION`). If the current layout matches the saved layout, the
  saved page is restored directly without `fz_lookup_bookmark()`. If layout
  changed (font size/line height), the existing layout-independent MuPDF
  bookmark lookup path runs as before and progress is rewritten with the new
  signature. The signature recorded is the layout of the document actually
  open (`doc_fs`, `doc_lh`), not a newly-selected setting, so re-layout does not
  silently invalidate bookmark restoration.
- **In-memory LRU cache of 2 open documents**: returning to the library stashes
  the current document (freeing its SDL views/textures); reopening the same
  book with the same theme/font/line-height reuses it without reopening the
  EPUB or re-laying out the current chapter. Theme/font/line-height changes are
  checked before reuse.
- **MuPDF store capped at 128 MB** instead of unlimited.

### Rendering and textures (`src/main.c`)

- `fill_round_rect()` draws only the rounded corner rows individually and the
  center body as one rectangle (instead of one call per row).
- **Text width cache** avoids repeated `TTF_SizeUTF8()` shaping calls for
  previously measured strings.
- **Sidebar render-target cache**: the sidebar is rendered into an ARGB8888
  SDL render-target texture and copied as a single operation per frame; it is
  regenerated only when mode, theme, battery, AC, WiFi, or IP state changes.
  Falls back to direct drawing if render targets fail.
- **Reusable MuPDF page pixmap** (avoids ~1 MB malloc/free each page) and
  **texture reuse**.
- **Both-direction neighbor prefetch**: keeps textures for current, previous,
  and next page (max 3 textures, ~3 MB) with one spare slot to recycle
  textures. Forward and backward page turns use cached textures; prefetch runs
  after presenting the frame in the reading direction and does not block the
  next key.

### Persistence and HDD (`src/main.c`, scripts)

- `write_atomic()` skips `fsync` for files under `/run/notebook` (tmpfs), still
  syncs outside tmpfs.
- `save_progress()` no longer rewrites `last` on every page turn (written on
  book open) and includes layout fields.
- **Async periodic flush every 120 s on AC** (was blocking every 30 s): spawned
  in background with `fork/exec` to `/dev/null`; critical paths (lid,
  suspend, low battery, poweroff, exit, sync) still wait for a full flush.
  Children are reaped with `waitpid`.
- `notbook-flush`: serialized with `flock`, copies only new/changed files via
  `cp -au`, and syncs only `/data` with `sync -f /data/state` (fallback to
  global `sync`).
- `/data` mounted with `noatime,commit=60,init_itable=0` (prevents background
  inode-table initialization I/O on the HDD).
- `notbook-power`: removed `touch /data` (metadata write to wake disk) and
  duplicate `sync`s; the incremental flush wakes/writes only if needed and
  syncs `/data`.
- `notbook-data-mount`: restores only small top-level state files and
  `progress/` to tmpfs; no longer copies `covers/` or `cache/` (app reads them
  directly from `/run/notbook`, `/data/state`, or `/usr/share/notbook`).
  Marks `notbook-ready` before optional work; boot USB import and WiFi power-off
  run in background (WiFi under `nice -n 19`, with stdio detached from OpenRC).
- `notbook-import-usb`: exits immediately when no removable device is present
  (no module loads, no `/data` access, no `sync`); only syncs and touches
  `usb-imported` if an EPUB was actually imported.
- Covers: lookup order `/run/notbook/covers`,
  `/usr/share/notbook/covers`, `/data/state/covers`; precomputed covers are
  read without copying to tmpfs.
- `notbook-start` waits for ready in 100 ms steps (was 500 ms).

### Boot, services and event loop

- `initramfs/init`: removed the full `/sys` `modalias` scan and
  `modprobe -a`; explicitly loads only required storage/USB/FS modules (ata,
  usb-storage, xhci/ehci/ohci/uhci, virtio, nvme, mmc, isofs, ext4, etc.).
- `src/evmon.c`: replaced 2 s polling and periodic `/dev/input` node scanning
  with **inotify** on `/dev/input` and indefinite `poll()` (zero idle
  wakeups); `SIGCHLD` ignored to avoid child-reaping wakeups. Falls back to a
  5 s scan only if inotify is unavailable.
- Main loop: USB import timestamp `stat()` every 5 s; `stat(/data/books)` only
  when WiFi is active (the only time the external rsync daemon can change the
  library), avoiding HDD metadata access on battery. `update_power_state()`
  only requests redraw when sidebar state actually changes. Disk policy
  (`notbook-disk on/off`) is launched asynchronously without `system()`.
- `scripts/preview-inner.sh` also seeds/copies `cache` into `/run/notbook/cache`.

### Files changed

- `src/main.c` — accelerator/outline/doc caching, progress signature, rendering
  optimizations, page texture prefetch/cache, async flush, polling and power
  changes.
- `src/seed.c` — build-time accelerator + outline generation with matching font
  callbacks and default CSS/layout.
- `src/evmon.c` — event-driven input/device monitor (no idle polling).
- `initramfs/init` — targeted module loading.
- `overlay/usr/local/bin/notbook-data-mount` — fast state restore, mount
  options, background optional tasks.
- `overlay/usr/local/bin/notbook-flush` — flock, incremental copy, filesystem-
  scoped sync.
- `overlay/usr/local/bin/notbook-import-usb` — early exit, conditional sync,
  import stamp only on actual import.
- `overlay/usr/local/bin/notbook-power` — no wake touch/duplicate sync.
- `overlay/usr/local/bin/notbook-start` — faster ready polling.
- `scripts/build-iso.sh` — seed cache key includes layout version and fonts,
  copies cache directory.
- `scripts/preview-inner.sh` — preview uses generated layout cache.
- `README.md` — updated persistence/cache docs and link to performance audit.
- `PERFORMANCE.md` — Spanish audit report with baselines, measurements, HDD
  rationale, and hardware validation list.
- `REPORT_EN.md` — this English report.

## 3. Before/after measurements (equivalent environment, not real hardware)

Same Docker `linux/386` environment, SDL dummy/software, 23 books, clean
`/run`, opened book 0 = *AI Engineering* (1,137 pages). "After" includes the
build-time seed layout cache as shipped in the ISO.

| Operation | Before | After | Improvement |
|---|---:|---:|---:|
| SDL + fonts initialization | 89.8 ms | 90.2 ms | unchanged |
| `rescan_library` (23 books) | 10.1 ms | 8.8 ms | slight |
| First (cold) library frame | 345 ms | 375 ms | see note |
| Warm library frame average | **160.1 ms** | **11.6 ms** | ~13.8× |
| Open 1,137-page EPUB (first open) | **24,704 ms** | **157 ms** | ~157× |
| Warm reader frame | 27.5 ms | 20.1 ms | ~1.4× |
| Next page (with prefetch ready) | 11.6 ms (max 13.3) | **3.2 ms (max 4.6)** | ~3.6× |
| Previous page | **43.3 ms** | **2.5 ms** | ~17× |
| `save_progress()` per page | 1.55 ms | **0.18 ms** | ~8.6× |
| End RSS (1 doc vs 2 cached docs) | 86.8 MB (HWM 96.9) | 55.0 MB (HWM 55.0) | lower memory |

Notes:
- Cold library frame now reads the 8 visible covers from
  `/usr/share/notbook/covers` (container overlay) instead of tmpfs pre-copied by
  `notbook-data-mount`; on real boot copying all 23 covers to tmpfs before ready
  is eliminated, so total time-to-usable-library should drop even though this
  isolated frame is slightly higher in the container.
- *An Elegant Puzzle* (538 pages): open went from ~5,688 ms (initial baseline
  measurement) to ~892 ms with the build cache (longer chapter 0), and
  reopening the recent book from the in-memory document LRU took **24 ms**.
- Prefetch after presenting the frame costs roughly 28–81 ms/page for *An
  Elegant Puzzle* and ~123 ms/page for *AI Engineering* in emulation. It runs
  off the key-press critical path, but real-hardware battery impact must be
  checked.
- Cache verification: total pages, all 145/28 outline entries, and page-0 pixel
  hash matched exactly between cached and full-layout paths (`OK`).

### Boot / HDD changes

Full netbook boot time was not measured. All shell scripts were syntax-checked
with BusyBox/Alpine, and `cp -au` / `sync -f` behavior was verified. Expected
boot wins to validate on hardware: targeted initramfs module list, no eager
cover/cache copy, no sync without USB, background USB/WiFi, less idle polling,
and async incremental flush.

## 4. HDD-specific rationale

- Live state stays in tmpfs; the HDD is touched only on flush/critical events.
- No `fsync` on tmpfs; no periodic disk writes on battery (only lid, suspend,
  low battery, poweroff, sync, exit).
- AC flush every 120 s, asynchronous, incremental (`cp -au`), scoped sync to
  `/data` rather than global `sync`.
- Covers/layout cache read directly from squashfs/ext4 on demand (8 visible
  covers or current book) rather than copying all state into RAM on each boot.
- ext4 `noatime,commit=60,init_itable=0`; no unsafe `barrier=0` /
  `data=writeback`.
- No heavy watchers/monitoring; one inotify watch on `/dev/input` for evmon,
  and no `/data` stat polling while WiFi is off.
- Battery spindown policy (`notbook-disk -B 1 -S 12`) kept; with reduced access
  the disk can remain asleep during reading.

## 5. Requires real-hardware validation

1. Real BIOS-to-library and BIOS-to-first-frame boot timings; profile
   `udev-settle`, `openrc default`, mount/squashfs. Consider reducing
   `udev-settle` or using `::once` for default runlevel based on measurements.
2. First open of a newly synced book (no build cache): measure current-chapter
   layout cost; consider chapter prefetch/incremental layout if needed.
3. Intel 945GM / KMSDRM: benchmark `opengles2` (llvmpipe) vs software renderer
   if feasible; confirm sidebar render target works under GLES2.
4. I/O scheduler (`mq-deadline` vs `bfq` if available), `read_ahead_kb`, and
   N270 cpufreq governor (`ondemand`/`powersave`); no unmeasured changes made.
5. Power/wakeup profiling (`powertop`, `iostat`, `vmstat` from outside the
   final image): idle wakeups, spindowns, reading battery drain, and whether
   next-page prefetch is too expensive on battery.
6. Lid/suspend/poweroff with incremental flush + flock; confirm no progress
   loss and disk wake sequencing.
7. b43 WiFi background power-off must not contend with the first frame; verify
   radio/LED off.
8. Installer/data partition: verify `init_itable=0` behavior on large existing
   filesystems and that `/usr/share/notbook/cache` is present in the installed
   squashfs.

---

# Iteration 2 — second performance pass (English)

Scope: continue from iteration 1 (commit `97e338c`) without redoing or undoing
its mechanisms. No real HP Mini hardware was available; new measurements use
the same Docker `linux/386` + SDL dummy/software environment unless noted as
offscreen/OpenGL, plus a full QEMU TCG KMSDRM/llvmpipe boot/render test.

## New findings

1. **Incremental flush correctness bug (iteration 1):** BusyBox `cp -au`
   compares mtimes with 1-second granularity. If progress was saved in the same
   second as the previous flush destination mtime, the newer file was skipped
   and could remain unpersisted. A no-change flush also traversed `/data/state`.
2. **Bundled EPUBs were read from `/data` (data HDD).** Although layout/outline
   caches and covers lived in SquashFS, EPUB chapter reads came from
   `/data/books` on ext4, potentially waking the HDD on chapter changes.
3. **Reopening a cached document still touched disk** for outline/accelerator
   checks, and unvisited chapters relied on incidental page cache.
4. **Library CPU hitches:** `ellipsize()` linearly popped UTF-8 characters and
   called `TTF_SizeUTF8` each step (O(n²)); first library frame ~465 ms and
   grid page changes ~108/245/85 ms in the container. Covers were loaded lazily
   while paging through the library.
5. **RGB24 GL page textures:** 3-byte rows (700×3 not 4-byte aligned) meant
   conversions on the KMSDRM/GLES2 path. Offscreen/OpenGL benchmark:
   `UpdateTexture+Clear+Copy+Present` ~61.8 ms RGB24 vs ~35.7 ms ARGB8888.
6. **Slow SIGTERM shutdown:** `signal()` with restart semantics did not wake
   `SDL_WaitEventTimeout`; SIGTERM exit took up to ~14.5 s. SDL already maps
   SIGINT/SIGTERM to `SDL_QUIT` and wakes the wait immediately.
7. **Remaining boot waits:** `udev-settle` in sysinit; 25 separate initramfs
   `modprobe` calls; 1 s media retry; serial console on default cmdline;
   resuming the last book drew/loaded the library behind the busy dialog.
8. **Remaining idle polling:** USB stamp polled every 5 s even while reading;
   battery poll 15 s; `notbook-disk wake` wrote metadata via `touch`; battery
   disk policy used aggressive APM level 1.
9. **Cross-chapter prefetch** could lay out a new EPUB chapter on the UI thread
   right after presenting a page, blocking keys during that layout.

## Implemented changes

### Persistence and HDD

- **Explicit dirty markers:** the app (`write_atomic`, covers, accelerator,
  outline, index, progress, settings, last, wifi, sync_url) and
  `notbook-brightness` create `/run/notbook/.dirty/<key>` containing the
  relative path after writing. `notbook-flush` moves markers into a per-run
  `.flushing.$$` directory, copies only those files to `/data/state`, and runs
  `sync -f /data/state`; with no markers it returns without touching `/data`.
  Markers created during a flush remain for the next flush; interrupted
  `.flushing.*` directories are recovered. No mtime/clock dependency.
- **Bundled books from SquashFS:** `Book.src` uses
  `/mnt/live/ro/data/books/<name>` when that SquashFS copy matches the
  `/data/books/<name>` size and mtime; otherwise `/data/books` is used. The
  logical index path stays `/data/books/...` for cache/progress compatibility.
- **Bounded page-cache warming:** when a book is opened and not restored from
  the document LRU, `posix_fadvise(SEQUENTIAL + WILLNEED)` warms up to 64 MB of
  the EPUB asynchronously in the kernel so later chapters read from RAM and the
  HDD can sleep; it adds no app RSS.
- **Outline and accelerator travel with document LRU:** stash copies the
  resolved outline; reopening from cache skips `load_outline()` and
  `ensure_accel_saved()`, so switching between recent books performs no cache
  file accesses.
- **Preload bundled covers** from `/usr/share/notbook/covers` into SDL textures
  after the first frame (15 extra; ~17 ms and ~1.3 MB RSS in container).
- **Disk policy:** battery `notbook-disk off` changed from `-B 1 -S 12` to
  `-B 127 -S 12` (allows 60 s spindown without the most aggressive head
  parking); `wake` reads 4 KB from the device instead of `touch` metadata.
- **Async flush failures** are checked in `reap_children()` and re-mark dirty.

### Rendering, text and MuPDF

- **BGRA/ARGB8888 page textures:** MuPDF renders into `fz_device_bgr` with
  alpha (4 bytes) and SDL uses `SDL_PIXELFORMAT_ARGB8888`, avoiding RGB24→RGBA
  conversion on GLES2. Verified visually in preview and with the QEMU render;
  offscreen/OpenGL measured 35.7 ms vs 61.8 ms.
- **Binary-search `ellipsize()`** over UTF-8 boundaries instead of linear
  per-character `TTF_SizeUTF8` calls; plus **library text preload** (up to 64
  books, ~35 ms) for title/author textures.
- **Deferred cross-chapter prefetch:** if the neighbor page crosses a chapter
  (checked via accelerator-backed `fz_location_from_page_number`), prefetch is
  scheduled ~250 ms after the page change; an early key is handled first and
  prefetch is recalculated. Same-chapter prefetch stays immediate.

### Boot and background activity

- **`udev-settle` removed** from sysinit and dependencies of `notbook-data` /
  `notbook-splash`; splash waits up to 2 s in 50 ms steps for `/dev/dri/card0`
  and skips if absent. `notbook-data` orders only `after udev-trigger`.
- **Initramfs:** single `modprobe -q -a` for required modules; `find_media`
  retries at 100 ms for the first 10 tries (then 500 ms).
- **Kernel cmdline:** removed `console=ttyS0,115200` from normal live/installed
  entries and added `loglevel=3`; debug/logs entry keeps serial console.
- **Resume last book fast path:** startup busy dialog is drawn over the reader
  placeholder, avoiding library covers/texts on that path; covers still preload
  after the first frame.
- **Loop:** USB stamp polled every 5 s only in library mode, checked once when
  returning from reader; battery poll 30 s; SDL handles SIGINT/SIGTERM so
  SIGTERM exit dropped ~14.5 s → ~0.14 s in container.
- **Installer:** confirmation now asks for `s` (accepts `s`/`S`) instead of
  `SI`; README updated.

## Iteration 2 measurements (equivalent environment, not hardware)

| Metric | Iteration 1 | Iteration 2 |
|---|---:|---:|
| SDL+fonts init | 90.2 ms | 81.2 ms |
| `rescan_library` | 8.8 ms | 6.2 ms |
| First library frame | 374.7 ms | **222.7 ms** |
| Warm library frame | 11.6 ms | **6.6 ms** |
| Open *AI Engineering* (1,137 pp.) | 156.9 ms | **133.4 ms** |
| Warm reader frame | 20.1 ms | 19.3 ms |
| Next page (prefetch ready) | 3.2 ms | 3.4 ms (noise) |
| Previous page | 2.5 ms | 2.8 ms (noise) |
| `save_progress()` | 0.18 ms | 0.09 ms |
| End RSS/HWM (2 docs in LRU) | 55.0 MB | 55.4 MB |
| Reopen recent book from LRU | 24.0 ms | **20.3 ms** |

Specific iteration-2 checks:

| Test | Before | After |
|---|---:|---:|
| First library frame (`bench_cover`) | 464.8 ms | **219.5 ms** |
| Library grid page 0 / 1 / 2 frame | 108.0 / 244.6 / 85.3 ms | **6.9 / 7.2 / 6.3 ms** |
| Preload extra bundled covers (15) | — | 17.2 ms, +1.3 MB RSS |
| Preload title/author texts | — | 34.6 ms |
| Offscreen GL page update+frame RGB24 vs ARGB8888 | 61.8 ms | **35.7 ms** (~1.7×) |
| Same-second progress update via flush | skipped (bug) | **copied OK** |
| No-change flush | traversed state | **no `/data` write (mtime intact)** |
| Interrupted flush recovery | — | **OK** |
| SIGTERM exit | ~14,465 ms | **~138 ms** |

QEMU full boot validation (TCG, KMSDRM/llvmpipe, 1024×600): new ISO boots
without `udev-settle`, resumes the last book, and renders theme/sidebar
correctly. QEMU boot times are not representative of real N270 hardware.

## Expected HDD behavior after iteration 2

- Bundled reading uses SquashFS (or warmed page cache), covers/texts are in
  RAM, cached-book switching skips cache file access, live state is tmpfs.
  On-battery reading should only write `/data` on critical flush/exit and only
  if dirty markers exist.
- Lid close with no changes does not write or sync `/data`; with new progress
  only changed JSON/markers are copied and `/data` is synced.
- `notbook-import-usb` without a removable device does not touch `/data`;
  `notbook-disk wake` is read-only; evmon remains inotify-driven.

## Remaining limitations and hardware validation (iteration 2)

- Validate on real hardware with `iostat`/`blktrace`/`powertop` (outside final
  image): HDD spindown during bundled reading, absence of ext4 journal/service
  wakeups, and sleep/wakeups while idle.
- Verify `notbook-disk -B 127 -S 12` actually spins down after 60 s on the HP
  Mini drive without extra start/stop cycles, and test read-only wake.
- Measure real effect of `posix_fadvise(WILLNEED)` (64 MB cap) on HDD/USB and
  ensure it does not contend with chapter-0 layout or first frame.
- Confirm `/mnt/live/ro/data/books` exists and matches mtime/size in live and
  installed systems; confirm synced/replaced books still use `/data/books`.
- Test boot without `udev-settle` on real hardware: evmon input/lid/brightness,
  `/data` label discovery and `/dev/dri/card0`; measure time to splash/library.
- On 945GM compare ARGB8888 vs RGB24 under opengles2/KMSDRM and confirm sidebar
  render target stability; measure whether llvmpipe or i915 is actually used.
- Validate lid/suspend/low-battery/OpenRC SIGTERM with marker flush; no lost
  progress, no leftover `.flushing` directory.
- Repeat full functional tests on hardware: WiFi/rsync, USB import, installer
  `s` confirmation, theme/font/line-height changes, layout-independent bookmarks.
- First open of a newly imported user EPUB still pays full-book reflow once
  (then cached); no lazy/incremental chapter layout was added to avoid
  complexity without hardware measurements.
- `/data` is still mounted rw at boot; ext4 `commit=60` metadata/journal may
  cause an initial wakeup. Read-only boot + remount-rw-on-write needs
  power-loss recovery validation.
- MuPDF 128 MB store showed no pressure (RSS ~55 MB with 2 cached docs);
  very large image-heavy user EPUBs may evict chapters. Two-document LRU kept.
- Notes remain absent from the codebase (removed in `9390b22`).

---

# Iteration 3 — WiFi regression fix, hardening and validation status

## Real HP Mini validation status

**Real HP Mini validation could NOT be performed from this environment.** No
USB/serial device is attached to this Mac and no reachable network/SSH service
was found on the local subnet (the HP Mini does not run sshd and its WiFi is
off by default). Therefore:

- **Validated in QEMU (TCG, KMSDRM/opengles2/llvmpipe, 1024×600):** boot without
  `udev-settle`, `evmon` running, `video=KMSDRM renderer=opengles2`, 23 books
  (23 from SquashFS), matching stat between `/mnt/live/ro/data/books` and
  `/data/books` (e.g. AI Engineering 29,959,016 bytes, same mtime), `/data`
  mounted `rw,noatime,commit=60,init_itable=0`, debug SSH over Ethernet DHCP
  (`10.0.2.15`) with the Mac public key.
- **Validated in Docker `linux/386` + SDL dummy/software:** compile, all-state
  previews, saved-network deletion + `.dirty` marker, atomic flush / same-second
  / no-op / interrupted-recovery tests, and app benchmarks (no regressions:
  open AI Engineering ~138 ms, warm library frame ~6.7 ms, grid page frame
  ~7 ms).
- **NOT validated on real HP Mini hardware:** actual boot timings, HDD
  spindown/APM behavior, real effect of `fadvise(WILLNEED)`, ext4/idle wakeups,
  i915 vs llvmpipe rendering, real b43 WiFi (fix was validated by code review,
  unit test and QEMU without WiFi hardware), lid/suspend/low-battery, and
  destructive HDD installation.

For real-hardware validation, the common ISO (`make iso`) includes
`openssh-server` with root `sshd` authorized by this Mac's public key
(`~/.ssh/id_ed25519.pub`), `notbook-net` (sshd + Ethernet DHCP), and optional
local `localwifi` as `/etc/notbook/localwifi.tsv` (mode 600). There is no
separate debug ISO anymore; the app reports `notbook 0.4`. Boot it on the HP
Mini, read its IP from the sidebar, `/var/log/notbook-net-boot.log`, or DHCP,
and `ssh root@<ip>`.

## Reported problem: WiFi no longer connecting

### Root cause found (iteration 1/2 regression)

Moving `notbook-wifi-off` to the background at boot let it run concurrently
with app/user WiFi actions:

- First boot after install (or empty library) immediately triggers
  `wifi_scan_and_show` or `trigger_sync()`; an early `W` key does the same.
- `notbook-wifi-off` used to `rm -f /run/notbook/wifi_keep`, wait/unblock b43,
  then `rfkill block wifi/all`, racing with `notbook-wifi scan` /
  `notbook-sync` while they were bringing the radio up and associating.
- Result: radio blocked mid/after connection and `wifi_keep` removed, so
  connection failed even with valid network/password.

### Fix implemented

- Shared **`flock` lock** `/run/notbook-wifi.lock` between `notbook-wifi`,
  `notbook-sync` and `notbook-wifi-off`.
- **`/run/notbook/wifi_wanted` marker** set by `notbook-wifi scan/connect` and
  `notbook-sync` when turning WiFi on. Boot `notbook-wifi-off` re-checks inside
  the lock and exits without touching the radio if `wifi_wanted` or `wifi_keep`
  exists; it no longer deletes `wifi_keep`. Explicit off from the app
  (`W` → Apagar WiFi → `notbook-wifi off`) still clears both markers and blocks
  the radio.
- **Saved-network source:** `notbook-sync` now reads only
  `/run/notbook/wifi.tsv` (live copy restored from `/data/state/wifi.tsv` at
  boot). It used to read `/data/state/wifi.tsv` too, which could resurrect a
  deleted network before the next flush.
- How connections are saved: plain `/run/notbook/wifi.tsv`
  (`SSID<TAB>PSK` per line; empty PSK = open network). App changes use
  `write_atomic` and create a `/run/notbook/.dirty/wifi.tsv` marker; flush
  persists it atomically to `/data/state/wifi.tsv`.

### Saved-network deletion and visible passwords (`src/main.c`)

- New `MODAL_WIFI_SAVED` reached from `W` → **Borrar red guardada**: lists all
  saved networks (scrolls above 10), `↑`/`↓`/`PageUp`/`PageDown`, `Enter`/`Supr`
  deletes selected, `Esc` returns to WiFi list. When empty it returns to the
  list; `write_saved_wifi()` writes the empty file and marks it dirty.
- WiFi password input now displays plaintext with `_` cursor instead of `*`
  masking, so it can be reviewed/edited.
- Unit-tested in Docker (`WIFI_DELETE_OK`: two saved networks → delete first →
  second remains and flush marker created).

## Iteration 3 robustness/performance changes

- **Atomic destination flush:** `notbook-flush` copies to `$dst.nbtmp`, does
  atomic `mv -f`, and only then removes the marker; on failure it removes temp
  and requeues marker. `notbook-data-mount` skips `*.nbtmp` and restores only
  `progress/*.json`, preventing truncated state/temp files after power loss.
  Tested: normal copy, same-second update, no-op without touching `/data`,
  interrupted `.flushing.*` recovery, no leftover temp files.
- **Atomic `.dirty` markers in the app:** `mark_dirty_rel()` writes content to
  hidden `.mk.<pid>.<seq>` then renames to final marker, avoiding concurrent
  flush seeing an empty marker and discarding it; shell glob ignores dotfiles.
- **`notbook-brightness`:** atomic temp+rename for both brightness and marker.
- **No unnecessary global `sync()`:** `flush_now()` now returns status;
  poweroff/suspend/exit/sync only fall back to global `sync()` when flush fails
  (previously always ran global `sync()` after a flush that already ran
  `sync -f /data/state`).
- **Deferred `fadvise(WILLNEED)`:** previously called inside `open_book()` before
  the first frame was presented; now stored as `warm_pending`/`warm_path` and
  executed after presenting the frame and preloading covers/texts, so it does
  not compete with chapter-0 layout or delay the first frame. 64 MB cap kept;
  real HDD/USB benefit still needs hardware measurement.
- **Safer no-`udev-settle` boot:** `notbook-start` waits up to 5 s (100×50 ms)
  for `/dev/dri/card0` before launching SDL KMSDRM (avoids failure/respawn if
  i915 registers late); `notbook-splash` waits equally up to 5 s.
  `notbook-start` only quits plymouth and sleeps 0.3 s if
  `/run/plymouth/pid` exists.
- **Sidebar fallback:** if renderer target creation/set fails, sets
  `sidebar_disabled` and draws directly without retrying every frame.
- **Validation log:** startup logs
  `biblioteca: N libros (M desde squashfs)` to verify bundled SquashFS routing
  on hardware/SSH.

## QEMU validation details (does not replace real hardware)

Booted `out/notbook-x86-debug.iso` in QEMU (`-cpu n270 -smp 1 -m 2048`,
KMSDRM/llvmpipe, 1024×600, e1000 with SSH hostfwd, data disk) and connected via
SSH with this Mac's key:

- `uname`: Linux 7.3.9-0-lts i686.
- `/proc/mounts`: `/dev/loop0 /mnt/live/ro squashfs ro` and
  `/dev/sda /data ext4 rw,noatime,commit=60,init_itable=0`.
- `/mnt/live/ro/data/books` has 23 EPUBs; AI Engineering matches
  `/data/books/AI Engineering...` size and mtime exactly.
- `/var/log/notbook.log`: `video=KMSDRM renderer=opengles2`, `salida 1024x600`,
  `biblioteca: 23 libros (23 desde squashfs)`.
- `/var/log/notbook-debug-net.log`: sshd + Ethernet DHCP OK.
- Processes: `notbook`, `notbook-start`, `notbook-evmon`, `notbook-disk`.

QEMU TCG timings were not used as performance evidence.

## Manual tests still pending on real hardware

1. **With debug ISO over SSH on the HP Mini** (when available):
   - Confirm `biblioteca: 23 libros (23 desde squashfs)` and SquashFS vs
     `/data` stat match.
   - `hdparm -C /dev/sda`, `/proc/diskstats`, `hdparm -B -S /dev/sda`: verify
     `-B 127 -S 12` spins down at ~60 s without excessive start/stop cycles, and
     read-only wake works without metadata writes.
   - While reading a bundled book across pages/chapters, check
     `/proc/diskstats`, `iostat`/`powertop` (outside final image): HDD asleep,
     no ext4/journal, udev, OpenRC or app wakeups; near-zero idle CPU/wakeups
     (30 s battery poll only).
   - Measure real `fadvise(WILLNEED)` 64 MB effect on first frame/chapter
     transition; remove/reduce if it competes or provides no benefit.
   - Repeat boot without `udev-settle`: keyboard, lid, brightness keys
     (`notbook-evmon`), `/dev/dri/card0`, `/data` label in live/installed.
   - Compare opengles2 ARGB8888 vs RGB24 on 945GSE, confirm i915 vs llvmpipe,
     sidebar render-target stability.
   - Test b43 WiFi: `W` scan/save/connect, delete saved network, Apagar WiFi,
     `S` sync; confirm lock fix resolves connection and password is visible.
   - Test lid close with pending flush, suspend/resume, low battery,
     SIGTERM/reboot, poweroff during flush; no leftover `.flushing.*`, no lost
     progress.
   - Full functional regression: library/search, bundled/imported EPUBs, pages
     ±, chapters, `G`, themes/font/line-height, layout-independent bookmarks,
     USB import, rsync, installer confirmation `s`.
2. **Destructive HDD installation** was not executed (requires explicit
   authorization and hardware); only syntax/logic of `s` prompt was verified.

## Remaining limitations (iteration 3)

- Real HP Mini validation remains the main pending item; debug SSH ISO is ready
  for remote validation once booted on the netbook.
- MuPDF 128 MB store, 2-document LRU and full reflow on first open of imported
  EPUBs are unchanged (no hardware evidence to change).
- `/data` is still mounted `rw` at boot; ext4 journal (`commit=60`)/mount may
  cause an initial wakeup. Read-only boot + remount-on-write needs power-loss
  recovery validation.
- Notes remain intentionally absent (removed in `9390b22`).

## Delivered ISO (iteration 3)

- Single common ISO: `out/notbook-x86.iso` (`make iso`), with root `sshd` by
  public key only, `notbook-net` (sshd + Ethernet DHCP), and optional local
  `localwifi` as `/etc/notbook/localwifi.tsv` (mode 600).


## Version/build identification on every ISO

Starting with version 0.4, every ISO shows `notbook 0.4` plus a UTC build ID
`YYMMDD-HHMM` generated at compile time (`scripts/build-iso.sh`, define
`NOTBOOK_BUILD_ID`) in the sidebar. It is also logged as
`notbook 0.4 (<build-id>)` in `/var/log/notbook.log`, so the booted ISO is
always identifiable even when semantic versions match.


## Final version/common-ISO adjustments

- Single version: `notbook 0.4` + UTC build ID.
- `localwifi` (two lines: SSID, PSK) is included only inside the common ISO as
  `/etc/notbook/localwifi.tsv` (mode 600); `notbook-data-mount` prepends it to
  `/run/notbook/wifi.tsv` at boot. There is no `/etc/notbook/debug-mode` or
  separate debug ISO; WiFi follows the AC/battery/button policy documented in
  `ARQUITECTURA.md`.


---

# Iteration 3 — real HP Mini hardware validation results

The real HP Mini 110-1000 was reached over SSH (WiFi `wlan0`, IP
192.168.1.121) while booted from a live debug ISO. The internal disk system
partition was then updated with a debug/development rootfs (normal app + SSH +
WiFi always on) preserving `/dev/sda2` `/data`.

## Observed hardware

- Linux 7.3.9-0-lts i686, 1998 MB RAM, no swap.
- Intel `i915gm` DRM driver; LVDS exposes only **1024x576** mode (app renders
  with logical 1024x600 scaled by SDL to 1024x576). KMSDRM renderer:
  `opengles2`.
- Broadcom 4312 `b43` with firmware 666.2 connected to
  `Pragmore / All Boys 2.4` using a password containing `!`; spaces, `/`, `.`
  and `!` work through `localwifi`/`wifi.tsv` without extra escaping.
- Storage: Seagate `ST9160314AS` 160 GB SATA (`sda1` 1 GB boot, `sda2` 148 GB
  `/data`), scheduler `mq-deadline`, `read_ahead_kb=8192`; live USB SanDisk
  Cruzer Blade.
- `/mnt/live/ro/data/books` and `/data/books` both have 23 EPUBs; AI Engineering
  matches size/mtime exactly (`29959016`, `1797369181`). App log on hardware:
  `video=KMSDRM renderer=opengles2` and
  `biblioteca: 23 libros (23 desde squashfs)`.
- Initial WiFi failure was `rfkill: WLAN hard blocked` (physical wireless
  switch/key off); after enabling it, WiFi connected successfully.

## Hardware findings and fixes

1. **SDL KMSDRM 1 ms polling (critical for idle CPU/battery):** real app idle
   used ~5% CPU (~100 jiffies/10 s, ~800 voluntary context switches/s); an
   isolated SDL test consumed ~15% in 6.5 s because KMSDRM lacks
   `WaitEventTimeout` and SDL 2.32 falls back to `SDL_Delay(1ms)` polling.
   Fixed by blocking `poll()` on duplicate keyboard `/dev/input/event*` fds
   and draining events with `SDL_PollEvent`, with non-restarting `sigaction`
   for instant signal wakeup. Hardware test binary: **0 CPU jiffies in 10 s**,
   0–1 context switches/2 s, RSS unchanged (~108 MB), immediate SIGTERM exit.
   (Physical/QEMU sendkey test pending on final ISO.)
2. **`notbook-disk wake` did not wake the HDD:** cached 4 KB read of
   `/dev/sda2` could be served from page cache; even `hdparm --read-sector 0`
   could be served from drive cache in standby. Fixed to a random 4 KB
   `O_DIRECT` read from the whole disk. Validated twice on hardware:
   `standby -> active/idle`, zero sectors written.
3. **Initramfs repeatedly mounted internal HDD on USB boot:** real dmesg showed
   `sda1`/`sda2` ro mount/unmount 3 times at 3.20–4.86 s while waiting for USB
   `sdb`. Fixed by skipping non-removable devices for the first 5 s when
   `live_media=iso` (with fallback). Pending re-measure on next real boot.
4. **HDD spindown/idle validated on hardware:** `notbook-disk off`
   (`-B 127 -S 12`) put the drive in `standby` after 70 s, APM 127, no
   `/proc/diskstats` changes. System idle ~99.8% in 10 s with debug console
   paused. No-op `notbook-flush` while in `standby`: rc 0, still `standby`,
   zero sectors written. App test dirty markers flushed `brightness` to
   `/data/state/brightness` on SIGTERM.
5. **Real boot timing (debug console ISO):** ready ~12 s from kernel start;
   WiFi associated ~18.7 s per dmesg, network/SSH ready ~26 s (b43 firmware
   load from USB + DHCP). QEMU timings not used.
6. `read_ahead_kb=8192` on `sda` showed no amplification on small reads
   (settings.json/EPUB read 20/32 KB whether readahead 8192 or 128), so it was
   left unchanged. App RSS ~108 MB on hardware (Mesa/i915 + SDL + MuPDF) on
   2 GB RAM.
7. OpenSSH 10.6 `PerSourcePenalties` locked out the source IP after sessions
   (`Not allowed at this time`); added `PerSourcePenalties no` in debug config.

## Installed internal system

`/dev/sda1` was updated with the debug/development rootfs
(`notbook 0.4d`, build `261216-1651`) which starts the normal app on tty1 and
keeps network + `sshd` in the background (Mac public key, local/saved WiFi
always on). `/dev/sda2` (`/data`: books, state, settings) was preserved. The
live USB is no longer needed to boot.

## Manual hardware tests still pending

- Reboot without USB; confirm installed boot, display, physical keyboard
  navigation and SSH over WiFi.
- Re-check dmesg on next USB boot that initramfs no longer mounts `sda1/sda2`
  before finding USB, and measure time to usable library.
- Validate keyboard/shortcuts with the new `poll()` input path on the final
  app (QEMU sendkey or physical HP Mini).
- Confirm battery spindown coexists with normal app (no debug-net/SSH) and
  lid/suspend/low-battery still work.

---

# Slow theme switching (regression after iteration 2)

## Cause

`accel_sig` included the theme (`<fs>-<lh>-t<theme>-v1.accel`), and MuPDF
also stores a CRC32 of the complete CSS in the accelerator and discards all
chapter page counts when any CSS byte changes — even though themes only change
colors. `seed` only precomputed the Sepia theme (0), so switching to
Claro/Noche/Ámbar for the first time had no accelerator and reflowed every
EPUB chapter (full-book layout, back to first-version cost).

## Fix (`src/main.c`, `src/seed.c`)

- One shared layout accelerator per `font_size`/`line_height`/`LAYOUT_VERSION`
  (`<id>.<fs>-<lh>-v<ver>.accel`) with no theme; `seed` writes the same name.
- On open, `open_accel_doc()` reads the accelerator into memory and replaces
  its CSS CRC32 field (offset 24 in MuPDF 1.28.7 format) with the CRC32 of the
  current theme CSS. The shared layout is reused by all four themes and
  `fz_count_pages()` stays instant.
- Legacy `-t0-` accelerator names remain accepted as fallback (their CRC32 is
  patched too); if missing or unrecognized, the normal unaccelerated path runs
  and the new canonical name is saved.

## Verification (native arm64 `notbook-dev` Docker, book 0 AI Engineering, p. 25)

| Operation | Before | After |
|---|---:|---:|
| Open theme 0 (seed/legacy accelerator) | 0.07 s | 0.06–0.09 s |
| Switch to theme 1/2/3 without own cache | 1.28–1.37 s (reflow) | 0.06–0.10 s |
| Switch again to same theme | 0.05–0.07 s | 0.06–0.08 s |

Generated BMPs for all four themes before and after are byte-identical
(`cmp OK`).

---

# PDF reader: background prefetch and faster opening (real HP Mini)

This iteration was measured **on the real HP Mini 110-1000** (Atom N270 1.6 GHz,
2 GB RAM, mechanical HDD, Alpine i386, build `261218-0016`), not in Docker.
Binaries were cross-compiled in the `linux/386` container and executed over SSH
on the netbook; non-UI harnesses used SDL `dummy` + `software` renderer on that
same hardware. Real PDFs were read from `/data/books` (HDD); the synthetic
corpus (small/large text, image-heavy, complex vectors, mixed sizes/rotations)
was copied to `/tmp/notbook-bench/books` (tmpfs) to isolate CPU from HDD I/O.
The final image was deployed and booted on the netbook; PDF zoom/scroll were
validated with `--shot` captures generated on the netbook.

## Bottlenecks found

1. **Synchronous viewer-thread prefetch.** After presenting a page, the main
   loop blocked `input_wait()` while rasterizing the neighbor. On the netbook
   Prompt Engineering (scanned JPX 1740×2001 pages) blocked **5,007.9 ms** per
   prefetch; Compiler Design had neighbors taking **~617 ms**; synthetic vector
   pages ~158 ms and large text ~61 ms. Any key during that render waited.
2. **First PDF page delayed by outline loading.** On *Suma Teológica* (1,026
   pages, 400 outline entries) `fz_load_outline()` cost **269 ms** before the
   first page. The cache signature also included `font_size`/`line_height`
   even though PDF layout is fixed, so changing EPUB text size invalidated the
   PDF outline cache. `seed` could only precompute the default signature.
3. **Unavoidable cold JPX decoding with stock MuPDF.** Prompt Engineering pages
   decode two JPEG 2000 images (image + SMask) at 1740×2001: **4.3–5.7 s** for
   a cold `fz_run_page()`; the same page once cached in the store takes
   **125–145 ms**. Rendering to 1/2, 1/4 and 1/10 destination size did not
   reduce cold time (~4.9–5.5 s): MuPDF/OpenJPEG still decodes full resolution.
   Background prefetch hides it while the user reads the previous page, but it
   cannot be removed without changing the decoder.
4. **MuPDF display lists: rejected by measurement.** On the netbook building and
   running a per-page display list was **slower** on the first render (Suma:
   render0 110→239 ms; Compiler: 245→314 ms; Prompt: 4,284→4,649 ms) and did not
   improve simple-text re-renders. The experiment was removed.
5. **`save_progress()` resolved a MuPDF bookmark on every PDF page** even
   though PDF progress stores the page index directly and never uses the
   bookmark on restore.

## Changes implemented

- **Persistent PDF prefetch helper process (`src/main.c`).**
  `pdf_worker_request()` launches `fork+exec` of the same binary in
  `--pdf-prefetch` mode once per open PDF. The helper opens its own document
  and `fz_context` (32 MB store cap, quiet callbacks), reads `"page zoom\n"`
  from a pipe, renders BGRA and places the pixmap in a shared `memfd` (64-byte
  header + up to 700×528×4 = 1.48 MB). `pdf_worker_poll()` uploads the result to
  the SDL texture on the UI thread; the helper stays alive/warm for the next
  page (its store keeps decoded images/resources). Cancelling an in-flight
  render (navigation, zoom, leaving the book, suspend, poweroff, shutdown)
  sends `SIGKILL` and reaps the helper; measured cancellation on the netbook
  was **1.6–2.8 ms**. `input_wait()` adds the completion pipe to `poll()`, and
  `reap_children()` recognizes the helper PID so its exit status is not lost.
  Without input fds (`poll()` unavailable, snapshots) the synchronous path is
  kept.
- **PDF outline:** fixed cache signature `pdf-v1` independent of font size/line
  height, also used by `src/seed.c` (the build cache key already hashes
  `seed.c`, so it regenerates). On a first open without cache, `open_book()`
  no longer loads the outline before rendering: it sets `outline_pending` and
  the main loop loads it after 250 ms of idle time following the first frame;
  any key postpones the load and `C` loads it synchronously.
- **PDF progress:** `save_progress()` skips `fz_location_from_page_number()` /
  `fz_make_bookmark()` for PDFs (one less MuPDF call per page; JSON stores the
  direct page index).

## Before / after measurements on the real HP Mini

### Real PDFs from `/data/books` (harness on the netbook, SDL dummy/software)

| Document | `open_book` before | `open_book` after | Page 0 render (repeat) | Neighbor prefetch: UI block before | Prefetch after (UI thread) | Cancel in-flight render |
|---|---:|---:|---:|---:|---:|---:|
| Prompt Engineering (68 pages, JPX) | 4326 ms | 4305–4822 ms* | 126→127 ms | **5007.9 ms** | request 1.15 ms; helper 5.7 s in background | 2.7 ms |
| Suma Teológica (1026 pages) | 375.0 ms | 244.9–247.0 ms | 3.9→3.8 ms | 5.6 ms | request 1.15 ms; helper 164 ms in background | 1.6 ms |
| Compiler Design in C (986 pages) | 371.8 ms | 343.0–345.2 ms | 53.2→53.2 ms | 5.8 ms (complex neighbors ~0.4–0.6 s) | request 1.26 ms; helper 130–618 ms in background | 1.6 ms |

\*Prompt is dominated by cold JPX decoding of page 0 (4.3–5.7 s with
CPU/thermal variation); outline was only ~38 ms for that PDF. On Suma the
400-entry outline (269 ms) stopped blocking the first page: ~35% less
`open_book`. The Suma/Compiler helper used **~8.3–8.6 MB RSS** idle after the
first render, plus the mapped `memfd` (~1.5 MB); its store is capped at 32 MB.
After a `SIGKILL`, requesting the page again (through the `reap_children` path)
returned a valid result in 7.9–11.1 ms for pages already cached by the helper's
store.

### Synthetic corpus on the netbook (tmpfs; median of 6 PDFs, ms)

| Metric | Before | After |
|---|---:|---:|
| Cold open (`open_book`) | 137.8 | 137.4 |
| First usable page | 137.8 | 137.4 |
| Warm page render | 52.6 | 52.2 |
| Forward navigation (swap with prefetch ready) | 0.45 | 0.42 |
| Backward navigation (swap with neighbor ready) | 0.32 | 0.22 |
| Distant page navigation (`G`/goto) | 56.1 | 56.2 |
| Reopen same PDF (document LRU) | 54.4 | 55.2 |
| Zoom 150% (first render) | 65.7 | 66.0 |
| Zoom 200% (first render) | 86.5 | 86.5 |
| 20-page sequence (average) | 50.3 | 50.6 |
| Harness peak RSS (median; image-heavy 42 MB) | ~17.8 MB | ~17.8 MB |

The synthetic table shows the render primitives are unchanged (no
regressions). The UX gain is UI blocking: before, prefetch added to the key
wait (up to 5 s on Prompt, 0.16–0.6 s on vectors/Compiler); now the UI thread
only pays **~1.2 ms** per request and rendering runs in the helper. PDF
zoom/scroll was validated on the netbook with snapshots (`pdf-100`,
`pdf-125-scroll`, `pdf-150`, `pdf-200`, `pdf-200-scroll`, `pdf-next-reset`):
textures measured 403×528 → 504×660 → 604×792 → 806×1056, vertical scroll
worked, and scroll reset on page change.

## Memory, HDD and trade-offs

- **Memory:** the parent adds ~1.5 MB of mapped `memfd` per open PDF; the idle
  helper is ~8.5 MB with a 32 MB store cap, and is destroyed when returning to
  the library, opening another book, suspending or powering off. There are no
  extra threads and no unbounded growth; `reap_children` and the main loop do
  not accumulate helper processes.
- **HDD:** sequential read behavior matches the previous prefetch (the helper
  opens the same PDF read-only and reads the next page); no periodic disk
  activity or `/data` writes were added for reading. Keeping the helper warm
  avoids reopening the PDF on every page turn.
- **Trade-offs / limitations:** first-page cold JPX PDFs still take 4–5 s
  (MuPDF decode); if the user turns the page before a slow JPX prefetch
  finishes, that explicit target render is synchronous on the UI thread
  (background prefetch itself no longer blocks idle waiting). Deferred outline
  loading can cost up to ~269 ms on the UI thread when uncached and idle; it is
  postponed by each key and `C` loads it immediately.

## Hardware validation still required

- Test the physical keyboard on build `261218-0016`: `Z` cycle, `↑`/`↓`
  scroll, page changes and `Esc` on the real PDFs in `/data/books`.
- Confirm lid/suspend (which now kills the helper), resume and poweroff leave
  no orphaned `--pdf-prefetch` processes.
- Measure battery spin-down/joules with the idle helper and long JPX pages, and
  test newly synced PDFs with no outline cache yet.

---

# PDF reader: reduced-resolution JPX decoding and asynchronous opening/navigation/zoom (iteration 0.5)

Measurements were taken **on the real HP Mini 110-1000** (Atom N270 1.6 GHz,
2 GB RAM, mechanical HDD, Alpine `linux/386`), against base build `261218-0016`
(commit `5139be7`) and the working builds of this iteration. Docker was used
only to compile; harnesses, captures and tests ran over SSH on the netbook with
SDL `dummy`/`software` for non-UI metrics. Real PDFs in `/data/books` (HDD):
*Prompt Engineering* (68 pages, JPX), *Suma Teológica* (1,026 pages, 400
outline entries), *Compiler Design in C* (986 pages) and *Bruja Brunilda en la
playa* (32 pages, JPX + JBIG2 mask). A synthetic PDF rotated 90° with JPX/SMask
was also tested.

## 1. Confirmed bottlenecks

1. **MuPDF decodes JPX at full resolution and ignores `l2factor`.**
   MuPDF 1.28.7 `source/fitz/load-jpx.c` calls `opj_decode()` with no resolution
   reduction / `opj_set_decode_area()`, and `image.c` forces `local_l2factor=0`
   for `FZ_IMAGE_JPX`. On the netbook, full-resolution decoding of Prompt
   pages cost ~3.08 s (1740×2001 main image) + ~0.64 s (JPX mask) per cold
   page; Bruja pages contain 2903×3948 JPX (~6.0 s for one image) plus a JBIG2
   mask (~0.94 s). Reducing the destination pixmap size did not change decode
   cost (verified previously and reconfirmed with `cp_reduce`).
2. **Explicit navigation blocked the UI thread.** With the previous prefetch
   helper, requesting a page before prefetch finished, or navigating to an
   unprefetched page, rendered synchronously in `reader_next/prev/goto` (up to
   ~1.7 s with reduced JPX, ~5 s before `pdfjpx`).
3. **Synchronous `open_book()`.** Opening Prompt/Bruja blocked the UI 4.45 s /
   17.40 s before `pdfjpx`; even with reduced JPX, 1.5–2.6 s of synchronous
   rendering remained before the first frame.
4. **Outline loading on the UI thread.** The deferred timer could still block
   ~269 ms on Suma when uncached; the helper process was not reused for outline.
5. **Synchronous full-page zoom re-render.** `Z` blocked the UI while
   rasterizing the new level; previously generated zoom levels were not reused.
6. **JPX decoded-image memory.** MuPDF retained full-resolution images in its
   store; Bruja peak RSS reached ~184–208 MB, exceeding the helper's 32 MB store.

## 2. Investigated capabilities (OpenJPEG 2.5.4 / MuPDF 1.28.7)

Verified on the netbook with a test binary linked against `libopenjp2` 2.5.4
and JPX streams extracted from the real PDFs:

| JPX image | Full (`cp_reduce=0`) | Half (`1`) | Quarter (`2`) | Eighth (`3`) | 1/16 (`4`) |
|---|---:|---:|---:|---:|---:|
| Prompt mask 1740×2001 | 643 ms | 217 ms | 86 ms | 46 ms | 32 ms |
| Prompt main 1740×2001 (3 comp.) | 3082 ms | 932 ms | 286 ms | 140 ms | 96 ms |
| Bruja 2903×3948 (3 comp.) | 6005 ms | 1343 ms | 367 ms | 126 ms | 61 ms |

Findings:
- `opj_dparameters_t.cp_reduce` works very well: 1/4 is ~10× faster and 1/8
  ~40× faster. MuPDF exposes no such control (`fz_load_jpx()` takes no
  `l2factor`), so a dedicated OpenJPEG fast path was implemented.
- `opj_set_decode_area()` (ROI/tiles) and `opj_set_decoded_resolution_factor()`
  exist in OpenJPEG, but scanned pages are one full-page single-tile image and
  the whole view is needed: resolution reduction (`cp_reduce`) is the right
  tool; ROI gives no benefit here.
- MuPDF **does** honor `l2factor` for JPEG and for JBIG2 masks when
  `fz_get_pixmap_from_image` is given a reduced destination `ctm`; for JPX it
  does not. For JBIG2 the decoder still works at full resolution, but output is
  subsampled during reading, avoiding a huge pixmap and the later
  `fz_scale_pixmap()` (~290 ms and ~11 MB less per mask).
- Rejected: display lists (already rejected previously), destination-size
  changes without `cp_reduce`, and band/ROI decoding.

## 3. Changes implemented

- **`src/pdfjpx.c` + `src/pdfjpx.h`:** an `fz_device` wrapper forwards all calls
  to the inner draw device and intercepts `/JPXDecode` images in `fill_image`.
  It computes `cp_reduce` from the image's actual device pixel size (after the
  zoom transform) with a 0.8 margin, decodes with OpenJPEG from memory
  callbacks, converts 8-bit components into an `fz_pixmap` with the original
  colorspace, decodes JPX masks the same way (non-JPX masks ask MuPDF for the
  equivalent `l2factor`), combines color+mask with
  `fz_new_pixmap_from_color_and_mask()` and hands an `fz_image` to the draw
  device. Unsupported variants (CMYK/SYCC, subsampling, odd bpc, internal
  alpha, decode/colorkey, odd masks) return `NULL` so MuPDF renders the
  original image: visual correctness always has a safe fallback. A bounded
  LRU cache of 4 reduced images per `fz_context` (main App and helper), keyed
  by `fz_image*` + reduce.
- **Asynchronous open/navigation/zoom via the helper:** the persistent
  `notbook --pdf-prefetch` helper accepts `"page zoom\n"` (up to 200% zoom;
  `memfd` enlarged for 1400×1056×4 + 100 KB outline) and `outline\n`.
  PDF `open_book()` opens the document, counts pages and delegates the first
  frame to the helper; it returns control in **3.6–31 ms** and draws a
  lightweight “Cargando página…” state. `reader_goto/next/prev` and
  `pdf_cycle_zoom()` use the same `pending_page/pending_zoom` state: if the
  explicit request matches the in-flight prefetch it is promoted (no duplicate
  render); otherwise the helper is SIGKILLed and a new request starts, without
  queuing obsolete renders. `pdf_commit_pending()` installs the texture, moves
  the previous page to the neighbor slot when appropriate, saves progress, and
  only then makes the requested page visible. `input_wait()` watches the result
  pipe in `poll()`, and `pdf_worker_poll()` runs before handling keys so a
  prefetch finishing together with a key press is reused.
- **Zoom preview and bounded cache:** on `Z` the logical zoom updates and the
  previous raster is immediately shown scaled while the helper produces the
  sharp level; 4 texture slots per page (100/125/150/200) make returning to an
  already-rendered level instant. Zoom cache is cleared on page change; no
  unbounded textures.
- **Asynchronous outline:** on first PDF open without cache, the loop asks the
  helper for `outline`; the helper serializes
  `page<TAB>depth<TAB>title` into the `memfd` and the loop applies/caches it
  (`pdf-v1`) without blocking input. `C` still loads synchronously if requested
  early; the fallback timer remains only for snapshots/no-input-fd environments.
- **Visible vs requested state:** `save_progress()` runs only when a page is
  committed visible; `Esc`/library/suspend/poweroff cancel pending work and kill
  the helper.
- **Build:** `Dockerfile` and `Dockerfile.dev` add `openjpeg-dev` (build only);
  `scripts/build-iso.sh` and `scripts/preview-inner.sh` compile `pdfjpx.c` and
  link `libopenjp2` (runtime already provided by `mupdf-libs`).

## 4. Before / after measurements on the real HP Mini

Base build: `261218-0016` (`5139be7`). New build: this iteration's code, compiled and deployed on the HP Mini as build `261218-0150` (commit `e71c493`) and verified booting with the app reading a real PDF (`Bruja Brunilda. Tontorrona`) and the helper idle (`sleeping`, ~12.4 MB RSS).
“Request” times are only UI-thread submission cost; **not** render time.
“Visible” is time until the requested texture is displayed.

### Opening / first usable page

| PDF | Base blocking `open_book` | New UI request | New time to first visible page | New total | Initial helper RSS |
|---|---:|---:|---:|---:|---:|
| Prompt Engineering (JPX) | 4453.8 ms | 3.6 ms | 1560.8 ms | **1564.4 ms** | 12.0 MB |
| Suma Teológica | 246.3 ms | 7.6 ms | 268.0 ms | 275.6 ms | 9.5 MB |
| Compiler Design in C | 343.7 ms | 31.6 ms | 369.9 ms | 401.5 ms | 11.4 MB |
| Bruja Brunilda (2903×3948 JPX) | 17398.1 ms | 9.0 ms | 2556.2 ms | **2565.2 ms** | 10.3 MB |

Prompt/Bruja are 2.8×/6.8× faster due to `pdfjpx`; Suma/Compiler pay ~25–58 ms
helper startup (fork/exec + opening doc in child) in exchange for input being
free within the first ~8–32 ms.

### Cold render / explicit navigation (page 2; request before prefetch finishes)

| PDF | Base cold synchronous render | New key handler | New visible from key | Base blocking prefetch | Note |
|---|---:|---:|---:|---:|---|
| Prompt Engineering | 5015.2 ms | 0.02 ms | 1727.1 ms (helper 30 ms ahead) | 5007.9 ms sync prefetch | reduced JPX + helper |
| Suma Teológica | 4.2 ms (p. 2) / 108.9 ms (far goto) | 0.03 ms (goto 0.06 ms) | 4.3 ms (p. 2) / 116.7 ms (goto p. 3) | 5.6 ms prefetch | helper stays warm |
| Compiler Design | 4.5 ms | 0.02 ms | 5.3 ms | 5.8 ms prefetch | |
| Bruja Brunilda | 16123.7 ms | 0.02 ms | 2594.4 ms | previous sync prefetch | reduced JPX + mask |

Rapid navigation (3 `→` presses during render): handlers **~0.02–4.9 ms** each;
obsolete requests are cancelled and the final requested page becomes visible
(Suma: 291 ms; Prompt: 247 ms; intermediate discarded pages are not rendered).
`Esc` during pending returns to the library without waiting for render.

### Warm render / zoom

| PDF | Warm re-render current page (base → new) | Sharp zoom 125 (preview UI) | Sharp 150 | Sharp 200 | Return to cached 100 |
|---|---:|---:|---:|---:|---:|
| Prompt Engineering | 126 → 151 ms | 236 ms (0.06 ms) | 324 ms (0.08 ms) | 3072 ms (0.09 ms; `cp_reduce=1`) | **0 ms** (0.02 ms) |
| Suma Teológica | 3.2 → 3.3 ms | 14.5 ms (0.06 ms) | 19.1 ms (0.09 ms) | 34.0 ms (0.08 ms) | **0 ms** (0.02 ms) |
| Compiler Design | 3.6 → 3.7 ms | 15.2 ms (0.05 ms) | 22.8 ms (0.08 ms) | 38.9 ms (0.08 ms) | **0 ms** (0.02 ms) |
| Bruja Brunilda | 238 → 282 ms | 1202 ms (0.05 ms) | 466 ms (0.09 ms) | 2010 ms (0.09 ms) | **0 ms** (0.02 ms) |

For every zoom the previous raster scaled is visible on the next frame
(<50 ms) while the helper produces the sharp texture; only 200% on large JPX
pages still takes ~2–3 s to become sharp (mitigated by preview and slot cache;
resolution was not lowered further to avoid detail loss at 200%). Bruja pays
+44 ms when re-rendering the same page in the main process due to scaling the
reduced raster; normal navigation uses prefetched textures and avoids it.

### PDF outline (empty cache)

| PDF | Base synchronous timer (UI block) | New UI request | New outline applied in background |
|---|---:|---:|---:|
| Suma Teológica (400 entries) | ~269 ms blocking UI | 0.63 ms | 133.3 ms (helper) |
| Prompt Engineering (45 entries) | ~38 ms | 0.05 ms | 14.1 ms |
| Bruja Brunilda (0 entries) | — | 0.05 ms | 2.9 ms |

### Visual / rotation validation

- Prompt page 2 and Bruja page 4 base vs new at 408×528 / 385×528: mean
  difference **1.89 / 1.57 levels** out of 255 (max 70/56 at resampling edges;
  0.23%/0.76% pixels >32). No structural artifacts.
- Synthetic PDF with `/Rotate 90` page and JPX/SMask: identical output
  (`max diff 0`), correct dimensions 683×528.
- Netbook `--shot` captures of zoom/scroll (`pdf-100`, `pdf-125`,
  `pdf-125-scroll`, `pdf-150`, `pdf-200`, `pdf-200-scroll`, `pdf-next-reset`)
  still work; synchronous snapshot path also validated.

## 5. Memory, helper lifetime and HDD

- **Parent:** RSS ~11.5–12.2 MB in the harness (no SDL/llvmpipe) with a PDF
  open; page/neighbor/spare SDL textures plus 4-slot zoom cache (typical
  portrait max ~7.6 MB); virtual `memfd` ~6 MB, but only current pixmap pages
  are touched (~1.5 MB at 100%, ~3.5 MB at 200%).
- **Helper:** initial RSS ~9.5–12 MB; MuPDF store capped at 32 MB; bounded
  4-image JPX cache; one process per open PDF, blocked in pipe `read()` when
  idle (no periodic CPU). Killed with SIGKILL on library return, book switch,
  suspend, poweroff, exit or when replacing an in-flight render. No orphaned
  `--pdf-prefetch` processes remained after the harness runs.
- **JPX memory:** harness HWM on Prompt dropped from ~67–84 MB to ~32 MB; on
  Bruja from ~184–208 MB to ~21–28 MB (helper has its own ~10 MB).
- **HDD:** same sequential page/read pattern; the helper opens the same PDF
  read-only and stays warm. No periodic writes or new `/data` activity; outline
  cache is still saved only when needed. Cancelling and relaunching the helper
  reopens the PDF (kernel page cache warm; startup cost is reflected in
  cancellation/replacement timings).

## 6. Trade-offs, limitations and outstanding hardware validation

- `pdfjpx` does not cover CMYK/SYCC/subsampled/internal-alpha JPX: those fall
  back to original MuPDF rendering (correct but slow); could be extended if
  real PDFs require it.
- First page on Suma/Compiler is ~25–58 ms later than before (helper startup),
  but UI responds within ~8–32 ms and is not frozen; on Prompt/Bruja first page
  is 2.8–6.8× faster.
- Sharp 200% zoom on large JPX still takes ~2–3 s (preview immediate, input
  free); future work could show `cp_reduce=2` first and refine later at the
  cost of a second texture/refinement pass.
- Killing the helper loses its warm context/cache; the next request pays cold
  startup/decode. Instant cancellation was prioritized over preserving cache.
- Still required on the physical netbook: test final deployed build keyboard
  interaction (zoom/scroll, navigation during “Cargando página”, Esc/G/C),
  lid/suspend/resume with helper active and idle, poweroff and no orphan helper,
  and battery/spindown measurements with the idle helper.

# PDF reader stabilization, lifecycle and splash (iteration 0.6)

Final build built, deployed and measured on the real HP Mini: **`261218-1341`** (ISO `out/notbook-x86-20261218.iso`, squashfs `047877ec…`, initramfs `edc545a6…`). Performance harnesses were compiled against the final sources and run on the netbook with `SDL_VIDEODRIVER=dummy`/`SDL_RENDER_DRIVER=software` (screenless metrics). Keyboard input was tested through a real Linux `uinput` device; physical key confirmation remains a manual pending test.

## 1. Lifecycle and JPX correctness fixes

- **PDF helper:** child installs `PR_SET_PDEATHSIG(SIGKILL)`; parent ignores `SIGPIPE` and writes commands with `pdf_write_cmd()`. Shared response is strictly validated (magic, kind, `w/h/stride/zoom`, page range, pixel cap); an invalid, unknown-kind or mismatched response discards the helper and calls `pdf_recover_pending()`: synchronous fallback render when the target page is not yet visible, otherwise keep the old page and show a notice. Outline failures fall back to `load_outline()`. Stale async results never overwrite the visible page; `save_progress()` runs only once the requested page/zoom is actually shown. `Esc`, book switch, library return, suspend and poweroff cancel and kill the helper.
- **Document cache:** `outline_loaded` survives LRU reuse (no duplicate outline request; correct chapter state). Suspend during a pending initial open restores or re-requests the page after resume.
- **JPX/OpenJPEG (`src/pdfjpx.c`):** exception-safe cleanup of `opj_image/stream/codec`; validation of `w/h/prec/WinX0` and dimension product; reject indexed colorspaces and non-single-component masks; a MuPDF mask may legitimately have `colorspace == NULL` and `n=1` (Bruja JBIG2 mask) and is accepted; if a colorspace is present it must be gray. Original MuPDF `fz_device` wrapping (identity draw device + `fz_run_page` with page matrix) is kept so fallback sampling stays consistent.
- **Splash (`notbook-splash-ctl`, `notbook-start`, `src/main.c`):** see section 4. Splash is no longer killed by `notbook-start` before waiting for data or during MuPDF/font setup.

## 2. Synthetic JPX suite (Docker linux/386 + OpenJPEG/MuPDF vs base without `pdfjpx`)

12 pages (640×480 unless noted) plus a `/Rotate 90` JPX/SMask page: RGB, gray, RGB+JPX mask, odd dimensions 333×77, 90° rotation, SYCC, CMYK, 16-bit gray, Decode array, ColorKey, subsampled, internal alpha. All completed without crashes/exceptions; rotated page is 683×528. Pixel difference (0–255) against base MuPDF render:

| Variant | Dimensions | Mean | Max | Pixels >32 |
|---|---:|---:|---:|---:|
| RGB | 408×528 | 0.396 | 255 | 0.346% |
| Gray | 408×528 | 0.311 | 255 | 0.148% |
| RGB + JPX mask | 408×528 | 1.244 | 253 | 1.324% |
| Odd dimensions | 700×373 | 0.000 | 0 | 0% |
| Rotated 90° (alongside 640×480 page) | 683×528 | 0.266 | 59 | 0.289% |
| SYCC | 408×528 | 0.410 | 255 | 0.348% |
| CMYK | 408×528 | 0.067 | 105 | 0.062% |
| 16-bit gray | 408×528 | 0.080 | 255 | 0.054% |
| Decode array | 408×528 | 0.272 | 254 | 0.263% |
| ColorKey | 408×528 | 0.329 | 255 | 0.293% |
| Subsampled | 408×528 | 0.326 | 255 | 0.257% |
| Internal alpha | 408×528 | 0.152 | 253 | 0.134% |
| Real Bruja 2903×3948 + mask, `/Rotate 90` | 683×528 | 4.487 | 78 | 0.339% |

Differences are concentrated on resampling edges (≤1.4% pixels >32); no structural artifacts or blank pages. Odd dimensions match exactly.

## 3. Helper lifecycle on the HP Mini (final sources, build 1341)

`life_test` harness (SDL dummy/software, temporary `RUN_DIR`, real books from `/data/books`, fresh process/state):

| Test | Final result |
|---|---|
| Open Suma and return to library | `ok=1`, page 1, 340×528 texture; helper terminated on library return |
| Kill helper during explicit goto to page 501 | synchronous fallback in **562.5 ms**, page 501 visible, helper dead/replaced |
| Kill helper during prefetch | job cleaned (`job_active=0`), no orphan; next navigation to page 503 OK |
| Kill helper immediately after opening PDF | synchronous fallback in **2127 ms**, page 1/408×528 |
| Kill idle helper, request next page | helper respawned (`newpid=4370`), page visible |
| `C` with outline pending | chapter modal opens with 400 entries, no block |
| Switch book while request pending | new open at page 1, 403×528, new helper |
| 8 open/close cycles of EPUB/PDF | RSS **17.50 → 15.77 MB**, no leftover helpers |
| Progress restore | saved 43 → restored 43 |

Clean final app run on netbook (EPUB `Learning LangChain`, idle): **0 CPU jiffies over 10 s**, no `/proc/diskstats` change, RSS 114.2 MB, `MemAvailable` 1.88 GB, no `--pdf-prefetch` process (book is EPUB). No orphans remained after tests.

## 4. Splash and handoff on cold boot (HP Mini, build 1341)

Real boot log (`/var/log/notbook.log`, `/proc/uptime`/app monotonic clock):

| Event | Uptime |
|---|---:|
| `notbook-splash` service launches ctl; early `modprobe -q i915` | 5.17 s |
| `card0` ready after loading i915 | 9.29 s |
| Own `plymouthd` started (replacing OpenRC plugin daemon) | 9.69 s |
| `notbook` process starts (splash still visible) | 17.53 s |
| Mesa/LLVM/gallium preload ends | 24.03 s (**6.40 s**, hidden by splash) |
| Splash stop requested (`quit --retain-splash` + fast release) | 24.12 s |
| DRM free for `init_sdl` | 24.26 s (**244 ms** after request) |
| `SDL_Init` / window / renderer | 75 / 528 / 91 ms |
| `display-ready` (first real content frame presented) | 27.25 s |

Splash stays visible roughly **9.7 → 24.1 s (14.4 s)**, versus ~3.7 s in the prior boot without these techniques and ~1.2–4 s in intermediate variants. Sequential preloading of `libLLVM.so.*` and `libgallium-*.so` removes the ~4.4 s black gap from first cold Mesa/EGL initialization (without preload `SDL_CreateWindow` measured 4,472 ms; with preload, 528 ms). Between releasing the splash and the first app dialog/window there is still a ~0.5–0.6 s gap (SDL takes DRM during init and cannot share it with Plymouth); when resuming a reader, the opening dialog appears there and the PDF page is ready ~3 s later (e.g. 27.25 s). Splash cannot literally stay until the reader paints the page because SDL KMSDRM needs DRM first; it does cover OpenRC waits, `/data` mount, MuPDF open, font loading and cold Mesa preload. `/run/notbook-display-ready` is created only on real content (library or reader with resolved page); `notbook-start` restarts splash if the app exits before that. First KMSDRM present is doubled to activate scanout.

## 5. Keyboard input (full evdev path with `uinput`)

Loaded `uinput.ko` and created a virtual Linux keyboard (`/dev/uinput`), restarting the app so it opened `/dev/input/event10`; keys were injected through the kernel input subsystem, not internal function calls. App received them via `poll()`/SDL and saved progress:

- `→ →`: page 74 → 76 → 78 of the open EPUB.
- `← ← ← ←`: page 78 → 74 (restored original progress).
- Virtual device was destroyed and app cleanly restarted; no stuck descriptors or extra processes remained.

SDL text input (`G` + digits + Enter) could not be injected with the virtual keyboard (SDL did not generate `SDL_TEXTINPUT` for that synthetic device), so `G`/`C` and the HP Mini physical keyboard (including PDF zoom/scroll and `Esc`) remain a **manual physical pending test**. This report does not claim they were physically tested.

## 6. Final PDF reader performance

`nav_probe` harness with final sources, real `/data/books` PDFs (same method as iteration 0.5): key handlers ~0.02–0.1 ms; rest is time until texture visible. Representative values (ms):

| PDF | First page visible | Next from key | Zoom 125 / 150 / 200 visible | Outline | Explicit goto | Rapid final |
|---|---:|---:|---:|---:|---:|---:|
| Prompt Engineering (JPX) | 1563 | 1685 | 236 / 324 / 3070 | 12 ms | — | 248 |
| Suma Teológica | 268 | 4.3 | 15 / 19 / 34 | 133 ms | 117 ms | 292 |
| Compiler Design in C | 370 | 4.9 | 15 / 23 / 38 | — | — | — |
| Bruja Brunilda en la playa (JPX+JBIG2) | 2559–2669 | 2215 | 1199 / 463 / 2004 | 2.9 ms | — | — |

Parent RSS in harness 10–13 MB; helper 10–12 MB; no idle helpers at end of each case. Bruja returned to ~2.6 s after accepting MuPDF masks without colorspace (`n=1`) and keeping the original wrapper.

Final synthetic corpus (same 6 pages as iteration 0.5; this run had the machine globally ~1.5× slower — base scan measured 171 ms vs 110 ms in the previous run — so absolute values are not comparable across boots; measured values recorded):

| PDF | Cold open | Warm render | Seq20 avg | Reopen LRU | RSS |
|---|---:|---:|---:|---:|---:|
| text-small | 207 ms | 83 ms | 77 ms | 89 ms | 18.0 MB |
| text-large | 256 ms | 97 ms | 97 ms | 101 ms | 18.0 MB |
| image-heavy | 117 ms | 77 ms | 96 ms | 85 ms | 22.1 MB |
| vector-complex | 256 ms | 218 ms | 211 ms | 227 ms | 17.8 MB |
| mixed-sizes-rot | 62 ms | 22 ms | 34 ms | 29 ms | 17.7 MB |
| single-page | 179 ms | 59 ms | — | 68 ms | 17.9 MB |

Stabilization/splash changes add no periodic idle work; the only new boot cost is sequential reading of ~240 MB of Mesa/LLVM into page cache (≈6.4 s on the HP Mini, hidden by splash) and early `modprobe i915` (~4.4 s, advances `card0` ~2 s and competes with boot I/O; total time to content ended ~3–5 s above the variant without early i915). Memory: ~240 MB reclaimable page cache, no pressure on 2 GB (1.88 GB available idle).

## 7. Real manual pending items

- Confirm on the HP Mini physical keyboard: `Z`/arrows in PDF, `G`, `C`, `Esc`, theme/font (`T`, `,`, `.`) and shortcuts during “Cargando página”.
- Lid/suspend/resume with helper active and idle, poweroff (`Q`), and no orphans after resume.
- Battery consumption/spindown with idle helper and long JPX pages.

---

# Battery-life optimization with Wi-Fi always on (iteration 0.7)

Final build: **`notbook 0.4` (`261218-1631`)**, deployed and booted on the real HP Mini (includes build `261218-1531` measured on battery plus the initial-brightness adjustment; rootfs `e8f3d0ae…`, initramfs `c68a08ec…`, ISO `out/notbook-x86-20261218.iso`). The previous system was backed up to `/data/.notbook-backup-261218-1341` without touching `/data`. Cold boot on **battery** was also validated with `261218-1631`: Wi-Fi connected automatically, LED `connected`, `ondemand`, no `snd*` modules and battery disk policy applied.

## Scope and battery measurement

The HP Mini was inspected and measured over SSH on real hardware (Atom N270, 2 GB RAM, ST9160314AS HDD, BCM4312, 945GM, Alpine `linux/386`). The baseline for CPU/display/audio/Wi-Fi proxies was taken with build `261218-1341` on AC. The final build `261218-1531` was also measured on AC for consumption proxies; **the user then unplugged the unit** and real battery discharge was measured for ~17 min on the final build (Wi-Fi always on). Baseline discharge on the old build could not be measured because the unit was only unplugged after the final build was deployed; therefore there is **real “after” discharge** and an **AC-measured proxy baseline**, with no “before” discharge number.

Battery method: `BAT1` exposes only `charge_now`/`charge_full`/`voltage_now` (`charge_full=1,993,000 µAh`, `charge_full_design=2,550,000 µAh`, no readable `power_now`/`current_now`), quantized at ~1 mAh; the gauge also stays at 100%/full-charge for the first ~8 min and then updates. Samples were taken every 10 s; `I = -Δcharge_now / Δt`, `P = I * mean_voltage` (charge in µAh, voltage in V, time in hours).

## Hardware and baseline (build `261218-1341`, AC)

- **CPU:** `acpi-cpufreq` 800/1067/1333/1600 MHz, `schedutil`; CPU ~99.8% idle; 30 s idle cpu0 residency: **57.4% at 1.6 GHz**, 32.1% at 800 MHz, 10.4% at 1067 MHz (`time_in_state`). `intel_idle` C1E/C2/C4 (C4 dominant).
- **App/daemons:** app 0 jiffies over 30 s; `poll()` lacked HUP/ERR cleanup for vanished input devices (a removed device could make the loop spin at 100%; fixed below).
- **Disk:** 0 sectors read/written over 30 s idle; AC APM `-B 254 -S 0`; battery `-B 127 -S 12` previously validated.
- **Display:** `intel_backlight` max `3,984,375`, saved brightness 15% = `597,656`, `bl_power=0`; **no idle dimming/blanking** (backlight always on).
- **Wi-Fi:** `b43`/BCM4312 associated, LED `b43-phy0::radio` `trigger=phy0radio`, `brightness=255`; `iw dev wlan0 set power_save on` returns **`-95 Not supported`** (b43 exposes no nl80211 PSM); `wpa_supplicant` running, `udhcpc` one-shot (`-n -q`, no daemon renewal); old policy turned Wi-Fi off on battery boot/unplug.
- **Audio:** `snd_hda_intel` loaded with `power_save=0`, HDA controller/codec active (`0000:00:1b.0`, IRQ 24) despite the product having no audio.
- **Books:** `biblioteca: 53 libros (0 desde squashfs)` — 22 bundled books with identical content in `/data/books` had different mtimes, so they were read from `/data` instead of SquashFS, and cache lookup preferred `/data/state/cache` over `/usr/share/notbook/cache`.
- **Suspend:** `/sys/power/mem_sleep` = `[deep]`, `/sys/power/state` includes `mem`; RTC wakealarm available (`rtcwake`).

## Changes implemented

1. **CPU governor `ondemand`** (`overlay/usr/local/bin/notbook-powertune`, boot service `notbook-powertune`): both CPUs switch from `schedutil` to `ondemand`. Measured real 30 s idle `time_in_state`: **99.1% at 800 MHz, 0.6% at 1067, 0.1% at 1333, 0.23% at 1600 MHz** (vs 32% at 800 / 57% at 1.6 GHz).
2. **HDA audio permanently disabled** (`overlay/etc/modprobe.d/notbook-power.conf`): blacklist `snd_hda_intel`, `snd_hda_codec_idt` and `snd_hda_codec_generic` (audio is not used and will not be used in notbook). Final boot verifies no `snd*` modules and no IRQ 24; `power_save=1` remains as an option if loaded manually.
3. **Idle display dimming/blanking and initial brightness** (`src/main.c`, `overlay/usr/local/bin/notbook-brightness`): after 60 s without keys dim to 35% of configured brightness (min 5%) and after 300 s turn the backlight off with `bl_power=4`. The first key wakes the screen and is consumed (no page turn, no text input); lid/resume `SIGUSR1` also restores brightness. No periodic timers: only two one-shot deadlines in `poll()`.
   **Initial brightness:** if the user has never adjusted brightness (no `/run/notbook/brightness` file), the default is **15% on AC and 5% on battery**, chosen at startup (and by `notbook-brightness` if a hardware key is used); it is not persisted as a user choice. As soon as the user adjusts it (`[`/`]`/`-`/`+` keys or `notbook-brightness`), it is stored in `/run/notbook/brightness` (flushed to `/data/state/brightness`) and that value always wins, on AC or battery, without being touched again. Verified with an isolated script test: no file applies 15% (AC) / 5% (battery) without creating the file; user file 42% applies 42% in both states.
4. **Event-driven, robust event loop** (`src/main.c`):
   - inotify on `/data/books` and `/run/notbook` (`/run/notbook/usb-imported`) replaces the 5 s `stat()` poll; netlink route (`RTMGRP_LINK|RTMGRP_IPV4_IFADDR`) updates IP/link immediately; base timeout 30 s.
   - If an `/dev/input/event*` fd reports `POLLHUP/POLLERR/POLLNVAL` or `ENODEV/EIO` (USB keyboard unplugged, `uinput` destroyed), it is closed and removed from the list, preventing a 100% CPU busy loop (found during the virtual-keyboard test).
5. **Wi-Fi always enabled** (`overlay/usr/local/bin/notbook-wifi`, `notbook-sync`, `notbook-data-mount`, `src/main.c`, `overlay/etc/modprobe.d/notbook-wifi.conf`):
   - `b43` is no longer blacklisted and loads at boot.
   - On boot (AC **or battery**) the app connects saved networks; automatic shutoff on battery boot/unplug was removed. `notbook-sync` reuses the existing connection and no longer turns Wi-Fi off at the end on battery. Explicit shutdown (`W → Apagar WiFi`/physical switch) remains soft-off amber.
   - **Persistent DHCP:** `udhcpc -f -p /run/notbook/udhcpc.pid` stays running and renews leases; `wpa_supplicant` keeps retrying if the AP disappears. With `NOTBOOK_WIFI_PERSIST=1` (boot/button) if the AP is initially down both keep retrying in the background without opening a modal or turning the radio off; the app shows “WiFi sin conexión; reintentando…”.
   - **Suspend/resume:** `notbook-power` and `suspend_now()` call `notbook-wifi resume` after waking; it re-enables the interface, restarts `wpa_supplicant`/`udhcpc` only if missing, and `notbook-power` sends `SIGUSR1` to the app to wake screen/state. Wi-Fi is not disconnected before suspend.
6. **Event-driven Wi-Fi LED** (`src/wifiled.c`, default service `notbook-wifiled`): C daemon independent of the reader; listens to netlink route, `/dev/rfkill`, uevent and inotify (`/run/notbook`, `/sys/class/leds|net|rfkill`), always owns `trigger=none` and is the only writer of `brightness`. Fixed states block in indefinite `poll()` (0 wakeups measured idle); `connecting`/`not_connected` wake only to toggle the LED.
7. **Bundled books from SquashFS / preferred cache** (`src/main.c`): accept a sha256 match from the cached index against `/usr/share/notbook/index.tsv` even when mtimes differ; `find_cache_file()` checks `/run/notbook/cache`, `/usr/share/notbook/cache`, then `/data/state/cache`. Final boot log: **`biblioteca: 53 libros (22 desde squashfs)`** (was 0).
8. **Service/script cleanup:** `notbook-wifi-off` is a compatibility no-op (boot auto-off removed); Wi-Fi scripts no longer touch LED triggers; `notbook-sync` keeps network daemons running after sync.

## After measurements (real hardware, build `261218-1531`, AC)

30 s idle sample with screen dimmed/no keys, reader open, Wi-Fi connected, and the debug SSH listener temporarily stopped to exclude repeated host probes to port 22 (the external probes generated unrelated network/CPU load; the listener auto-restarts afterwards):

| Metric | Baseline (`261218-1341`) | After (`261218-1531`) |
|---|---:|---:|
| CPU governor | `schedutil` | `ondemand` (both CPUs) |
| Idle residency at 1.6 GHz (cpu0, 30 s) | **57.4%** | **0.23%** |
| Idle residency at 800 MHz (cpu0, 30 s) | 32.1% | **99.1%** |
| Total CPU busy (30 s, 2 threads) | ~0.15% | ~0.15% (99.8% idle) |
| App `utime+stime` / context switches | 0 jiffies / ~0–10 per 30 s | 1 tick (~10 ms) / ~10 per 30 s |
| `notbook-wifiled` idle | n/a | 0 ticks, **0 context switches** |
| `notbook-evmon` idle | 0 ticks | 0 ticks, 0 context switches |
| Disk (`/proc/diskstats`, 30 s) | 0 sectors | **0 sectors** |
| Idle network (`wlan0`, 30 s) | ~9.2 KB RX / 148 B TX | ~5.9 KB RX / 688 B TX (LAN background) |
| Audio modules/IRQ | HDA loaded, IRQ 24, active | no `snd*`, no IRQ 24 |
| Books from SquashFS | 0 of 22 | **22 of 22** |
| Connected LED | `phy0radio` / 255 | `trigger=none` / 255 steady, state `connected` |
| Idle screen | no dim/blank | 5% at 60 s, `bl_power=4` at 300 s |

Additional functional tests on the real unit:

- **LED:** connected = `state=connected`, `brightness=255` steady; `notbook-wifi disconnect` → `connecting` with `brightness` alternating 255/0 every ~300 ms; after 8 s → `not_connected` alternating every ~900 ms; reconnect → `connected`; `notbook-wifi off` → `disabled`, `brightness=0` steady; `connect` → `connected`; `resume` after killing `wpa_supplicant`+`udhcpc` → processes restarted, IP and `connected` state restored.
- **Reconnection:** `ip link set wlan0 down/up` → app state `connecting` then back to `connected` in ~2 s, keeping `wpa_supplicant`/`udhcpc` and IP.
- **Suspend/resume:** 18 s RTC alarm + `notbook-power suspend`; `/sys/kernel/debug/suspend_stats` **`success: 1, fail: 0`**; uptime +21.48 s, IP `192.168.1.121`, LED `connected` 255, `wpa_supplicant`/`udhcpc`/`wifiled` alive, screen brightness restored.
- **Keyboard and screen:** with a virtual `uinput` keyboard (picked up by the app after restart), `→` advanced page 74 → 75; after 60 s the screen dimmed to 5% and a later `→` only woke the screen (page stayed 75, brightness 597,656); destroying the `uinput` device left the app at 0 ticks/5 s (HUP fix works).
- **Backlight blanking:** idle off verified (`bl_power=4`, log `pantalla: apagada por inactividad`); wake via `SIGUSR1`/key restores `bl_power=0` and the user brightness.

## Real battery-discharge measurement (build `261218-1531`)

The unit was unplugged at uptime `517.27 s` (`AC0/online=0`, `BAT1 status=Discharging`), with the app open on an EPUB (page 75), Wi-Fi connected (`192.168.1.121`, `wpa_supplicant` + `udhcpc` alive), LED `connected`, and disk in `standby`/APM 127 throughout. The display went through its natural phases: 15% (60 s) → dimmed 5% (4 min) → off `bl_power=4`; it was then held on at 15% with `SIGUSR1` every 10 s (~2.3 min) and allowed to dim back to 5% (~1.8 min). Every sample showed `wifi=connected`, `ip=192.168.1.121`, `disk=standby`, LED `state=connected`/`trigger none`/`brightness=255`; no network process dropped and there was no disk I/O.

| Measured phase (uptime) | Window | `Δcharge` | Mean current | Mean voltage | Mean power | Notes |
|---|---:|---:|---:|---:|---:|---|
| Screen off (`bl_power=4`, saved 5%) | 1017.8–1147.8 s (130.0 s) | 29.0 mAh | **0.803 A** | 11.997 V | **9.64 W** | 94→93% |
| Screen on 15% (`brightness=597656`) | 1157.8–1298.5 s (140.6 s) | 32.0 mAh | **0.819 A** | 11.972 V | **9.81 W** | 93→91% |
| Screen dimmed 5% (`brightness=199218`) | 1429.2–1539.5 s (110.3 s) | 24.0 mAh | **0.784 A** | 11.900 V | **9.33 W** | ended at 89% |
| Mixed post-gauge average | 1017.8–1539.5 s (521.7 s) | 116.0 mAh | **0.800 A** | 11.961 V | **9.57 W** | ~0.7–0.8%/min; 100→89% in ~17 min since unplug |

Interpretation:

- **Measured reader usage with Wi-Fi connected and HDD asleep: ~0.80 A / ~9.6 W** at the battery. With `charge_full=1,993,000 µAh` (~23.9 Wh at 12 V), estimated runtime at this rate is **~2.5 h** (100%→0%), consistent with the observed 100→89% in ~17 min; design capacity is 2,550,000 µAh (current health ~78%).
- Gauge quantization (~1 mAh per sample, ~±0.4 W over 2 min windows) **cannot statistically separate** the ~0.2 W difference among 15% screen on, 5% dimmed and off; the user's saved brightness (15%) is already very low and the backlight is small compared to the platform. Display savings are larger at high brightness (≥50%); the `bl_power=4` mechanism itself is verified working.
- The test confirms the central requirement: **on battery Wi-Fi stayed enabled and operational, LED stayed `connected`, and the disk stayed in `standby`**, with no automatic radio shutdown or disconnects.
- Scanned/JPX PDF and active Wi-Fi transfer scenarios were not measured on battery; page turns/renders are transient (already timed in earlier iterations) and add no continuous idle load.

## Additional on-battery tests (build `261218-1631`, AC unplugged)

After build `1531`, build `261218-1631` (only adds initial brightness defaults and confirms HDA audio disabled) was deployed **while the unit was still unplugged**. `deploy` uploaded rootfs/initramfs over Wi-Fi, rebooted, and **cold boot on battery** was validated:

- Boot log: `alimentación: batería` at 19.6 s, `notbook 0.4 (261218-1631)`, `biblioteca: 53 libros (22 desde squashfs)`, `display-ready` at 29.5 s.
- Wi-Fi connected automatically on battery (IP `192.168.1.121`, `wpa_supplicant`+`udhcpc` alive, `state=connected`), LED at 255, `ondemand` on both CPUs, **no `snd*` modules**, persisted user brightness 5%, battery disk policy applied.

### Accumulated discharge and estimated runtime

- **First leg (build `1531`, no reboot):** unplugged at uptime 517 s at 100%; at uptime 3431 s (48.6 min later) it was at **67%** → 33% in 48.6 min = **0.682%/min**; linear extrapolation **~2.44 h** 100→0%.
- **Second leg (build `1631`, battery cold boot):** 64% near boot → 45% at uptime 1645 s (26.8 min including tests) = **0.710%/min**; extrapolation **~2.35 h**.
- **Overall:** 100% → 45% in ~79 min total (including deploy upload and reboot), ~**0.70%/min**, estimated **~2.4–2.5 h** from 100% to 0% reading with Wi-Fi connected and screen 5%/off; at the last sample ~50 min remained to the 10% auto-suspend threshold and ~64 min to 0%. Design capacity is 2550 mAh and current health ~78% (charge_full 1993 mAh), so a new battery would scale proportionally at the same profile.

### Wi-Fi/LED on vs off (measured on battery, screen off, `ondemand`)

Paired 231 s per phase on build `1631` (Wi-Fi turned off with `notbook-wifi off` for the measurement and reconnected automatically by the script afterwards; LED went from blue 255 to amber 0 and back to connected):

| Phase (231 s, display `bl_power=4`, disk `standby`) | `Δcharge` | Mean current | Mean voltage | Power | LED / Wi-Fi |
|---|---:|---:|---:|---:|---|
| Wi-Fi connected | 57.0 mAh | **0.886 A** | 11.242 V | **9.97 W** | `connected` / 255 |
| Wi-Fi off (soft-off) | 51.0 mAh | **0.793 A** | 11.201 V | **8.89 W** | `disabled` / 0 |
| Paired difference | 6.0 mAh | **~0.09 A** | — | **~1.0 W** | (gauge quantization ~±0.3 W) |

Earlier connected/blank samples gave 0.803 A / 9.64 W; keeping Wi-Fi+LED on therefore costs on the order of **~0.5–1.1 W** given the 1 mAh gauge quantization. After restore the script left IP `192.168.1.121`, `state=connected`, LED 255 and both daemons alive; no background script lost its session.

### CPU `ondemand` vs `schedutil` (battery, screen off, Wi-Fi connected)

A/B 230 s phases on the same boot:

| Phase | `Δcharge` | Current | Power | Note |
|---|---:|---:|---:|---|
| `ondemand` | 53 mAh | 0.827 A | 9.21 W | both CPUs |
| `schedutil` | 54 mAh | 0.843 A | 9.35 W | both CPUs, restored to `ondemand` |
| `ondemand` (follow-up check) | 25 mAh in 110 s | 0.816 A | 9.03 W | governor restored |

The battery-power difference (~0.15–0.3 W) is near gauge quantization noise, but `ondemand` was never worse and the frequency-residency improvement (57%→0.2% at 1.6 GHz) is clear with no latency cost; `ondemand` is kept.

## LED state mapping (HP Mini 110-1000)

Verified hardware: a single LED class device `/sys/class/leds/b43-phy0::radio` (`max_brightness=255`), bi-color; the HP manual documents **blue = wireless device on, amber = all wireless devices off**. The driver exposes neither an independent dark/off state nor a timer blink trigger (available triggers: `phy0radio/phy0assoc/phy0rx/phy0tx/rfkill0`). Literal “disabled = LED off” and “connected = steady amber” cannot both be represented distinctly, so the closest reliable behavior was implemented, preserving the connected indication the user said already worked:

| Real Wi-Fi state | LED (`trigger=none`) | `brightness` | LED wakeups |
|---|---|---|---:|
| Disabled / explicit off / no radio | Steady amber (hardware “wireless off” indicator) | 0 | 0 |
| Enabled, not connected (no AP/IPv4) | Slow blink (alternating blue/amber) | 255/0 every 900 ms | blink only |
| Connecting / reconnecting / waiting DHCP | Fast blink (8 s grace, then slow) | 255/0 every 300 ms | blink only |
| Connected (associated + IPv4) | Steady blue (hardware “radio on” state) | 255 | 0 |

`notbook-wifiled` rewrites `trigger=none` on startup/LED change so other triggers cannot override it. State is published in `/run/notbook/wifiled.state` for diagnostics. RX/TX activity indication was intentionally not added so it cannot mask link state.

## Wi-Fi power saving and suspend trade-off

- `iw dev wlan0 set power_save on` → `command failed: Not supported (-95)`; `b43` exposes no nl80211 PSM, so no unsupported wireless power-save mode was enabled. No periodic background scans while connected (wpa_supplicant only scans when association is lost).
- Persistent `wpa_supplicant` + `udhcpc` avoid periodic disconnect/reconnect cycles; DHCP renews leases without dropping sessions.
- Suspend keeps Wi-Fi associated (no disconnect before `mem`) and reuses the connection/IP after resume in the RTC test; the actual S3 power cost of keeping association vs reconnecting was not measured with a wattmeter/battery. `resume` tolerates driver association loss by restarting missing daemons/letting `wpa_supplicant` retry.

## Regressions, trade-offs and pending work

- **Battery:** final-build real discharge was measured (~0.80 A / ~9.6 W, ~2.5 h estimated reading with Wi-Fi on and HDD asleep, screen 5–15% or off). **The “before” discharge baseline is still missing** (the unit was unplugged only after the final build was deployed), so no measured before/after percentage exists; the improvement is supported by measured proxies (CPU residency at 1.6 GHz 57%→0.23%, audio off, zero daemon wakeups/disk I/O in idle). Repeating discharge with the previous rootfs is pending if an exact before/after figure is needed. Scanned/JPX PDF and active Wi-Fi transfer on battery were not measured.
- **LED:** visual color was not confirmed with the user (“no toques nada de eso, ya funciona”); sysfs mapping/transitions were verified. If steady amber is required for connected, the hardware forces choosing another distinguishable state for disabled (no independent dark state).
- **Real AP loss/restore:** emulated with `wlan0 down/up`; physically cutting/restoring the AP remains to be tested (including DHCP renewal).
- **Physical lid:** suspend tested via RTC alarm + `notbook-power suspend`; physical lid close/open remains to confirm app screen wake (`SIGUSR1` path already tested).
- **UX trade-offs:** screen dims to 5% at 60 s (current brightness setting 15%) and blanks at 5 min; any key only wakes. Constants `DIM_IDLE_MS`/`BLANK_IDLE_MS`/`DIM_PERCENT` in `src/main.c` are tunable. Battery boot and HDD spindown with Wi-Fi always on could not be physically tested on battery; disk policy is unchanged (`-B 127 -S 12` on battery) and Wi-Fi does not touch `/data`.
- **Build:** app/wifiled compile clean with `-Wall`; `make iso` only emits the expected `update-extlinux.conf` initramfs warnings.

---

# Iteration 0.8 — local web server, cleanup, clock, W and reboot (build `261218-2110`)

Final build deployed and tested on the real HP Mini: **`notbook 0.4` (`261218-2110`)** (`out/notbook-x86-20261218.iso`). Wi-Fi and LED behavior was not changed in this iteration (same as 0.7).

## Changes

- **Webcam removed:** `notbook-webcam.conf` blacklists `uvcvideo`, `uvc` and `videodev`; udev rule `98-notbook-webcam.rules` sets `authorized=0` for USB `10f1:1a0f` (Webcam-101). Verified after boot: no `uvc*`/`videodev` modules and the USB device has `auth=0`.
- **`rsyncd` removed from the netbook:** deleted `/usr/local/bin/notbook-rsyncd`, `/etc/notbook/rsyncd.conf` and its calls in `notbook-wifi`/`notbook-sync`/UI. SMB (`smbd`) remains; the `rsync` client used by `notbook-sync` against the host is unchanged.
- **Clock on every Wi-Fi start + RTC:** `timesync_try` no longer requires AC; it runs on Wi-Fi start/connect (boot, `W`, physical button, saved connection, IP gain via netlink, AC plug). `notbook-timesync` keeps a 120 s throttle and runs `hwclock -u -w` after success. Verified across two boots: system `date` and `hwclock -r` match; the RTC no longer stays ~4 h 48 min behind.
- **`W` when Wi-Fi is off:** `wifi_scan_and_show` detects an inactive radio, first tries saved networks (`NOTBOOK_WIFI_PERSIST=1 notbook-wifi connect`), then scans/opens the list to Disconnect, select another network, delete saved ones or Power off Wi-Fi; on success it triggers NTP. Verified on hardware with a `uinput` virtual keyboard: `state=disabled` → `W` → `state=connected`, IP `192.168.1.121`, LED 255, `wpa_supplicant`+`udhcpc` alive; `Esc` closes the list. (The previous lockout test failed because `uinput` was not loaded and the helper mapped Q/R wrongly, not an app bug.)
- **`R` in the `Q` dialog:** modal is now “¿Apagar o reiniciar notbook?” with `Enter=Apagar`, `R=Reiniciar`, `S=Suspender`, `Esc=Cancelar`; `do_power_action()` saves progress, cancels the PDF helper, flushes and execs `reboot`/`poweroff`. Verified with `uinput`: `Q`+`R` rebooted the HP Mini; it came back with uptime 0, build `2110`, Wi-Fi IP, correct system clock and RTC.
- **Library auto-suspend:** in `MODE_LIBRARY`, no modal, on battery (`!ac_state`), after 300 s without input it calls `suspend_now("Inactividad en biblioteca")` (notice “Suspender”, flush, `mem`); not applied in the reader. **Physical battery unplug test still pending** (unit was plugged in and charging during this session); `suspend_now`/`rtcwake` was already validated (`success:1`).
- **Deeper display off investigated (not implemented):** `card0-LVDS-1/dpms` is read-only (`0444`) and writing `fb0/blank` does not change the KMSDRM CRTC/DPMS. Powering down the CRTC would require managing SDL's DRM master or closing/reopening SDL (losing textures, slow wake) with no guaranteed measurable gain over `bl_power=4`; rejected.
- **Local web server `notbook-web` (`src/webd.c`, default service, port 80):** form to upload multiple `.epub`/`.pdf` streaming to a hidden temp file + `fsync` + atomic `rename` + dir `fsync`, list with size, rename, delete with confirmation and download. No auth (LAN); validates basenames, extension, duplicates; tested in Docker and on the HP Mini.
  - Real HP Mini test (Wi-Fi `b43`, AC): upload of `Designing Data-Intensive Applications…epub` (8,577,565 B) in **22.66 s = 378,598 B/s (~0.38 MB/s)**; download in **18.19 s = 471,595 B/s (~0.47 MB/s)**, byte-identical (cmp OK). Rename, list and delete reflected in `/data/books` and listing; duplicate rejected.
  - Measured bottleneck is the `b43` Wi-Fi link (HTTP itself is light); SMB remains available for comparison, and the web server is open at `http://192.168.1.121/`.

## Pending

1. Test library auto-suspend on battery physically (unplug AC, library mode, idle 5 min).
2. Formal SMB vs HTTP benchmark with the same file (HTTP measured ~0.38/0.47 MB/s); if only web is used, consider disabling `smbd` to save its three processes.
3. Visual LED confirmation and physical AP loss/restore; physical keyboard/lid.
4. Runtime with scanned/JPX PDF and active Wi-Fi transfer; the build `1631` battery estimate remains **~2.4–2.5 h** (Wi-Fi connected, screen 5%/off, current battery ~78% health).

---

# Iteration 0.9 — web UI tweaks and documentation cleanup (build `261218-2141`)

Final build deployed and verified on the real HP Mini: **`notbook 0.4` (`261218-2141`)** (`out/notbook-x86-20261218.iso`). No changes to the app, reader, Wi-Fi, power policy or measured performance.

## Changes

- **Centered web header:** `GET /` centers the title and subtitle in a `<header>`; the book table and upload form are unchanged.
- **Actions on one row:** rename and delete are wrapped in a flex container (`div.acts`), so the **Borrar** button sits next to **Renombrar** instead of below it; it is styled as an outlined red button (light background, red text, solid hover) to avoid competing with the primary action and keep row height stable. On narrow screens actions wrap.
- **Free space next to the counter:** `handle_index()` calls `statvfs(g_books)` and shows `f_bavail * f_frsize` with the same formatter (`GB`/`MB`/`KB`/`B`) beside the book count, e.g. `58 libros · 143.68 GB libres`.
- **Documentation:** README now has a short description with no status section and no links to reports; `IDEAS.md` removed; `books/` kept empty with `.gitkeep` and `.gitignore` so EPUBs are not versioned. Links to `PERFORMANCE.md`/`REPORT_EN.md` remain only in `AGENTS.md`.

## Validation

- `webd.c` compiles cleanly with `-Wall` in the `linux/386` build; functional listing test in Docker (counter with free space and inline action forms).
- On the HP Mini after deploy (`261218-2141`): `GET /` returns the centered `<header>` and `58 libros · 143.68 GB libres` beside the listing; the `notbook-web` service keeps listening on port 80.

---

# Iteration 0.10 — rsync Sync removal (build `261219-0033`)

Library sync over `rsync` was removed from both the app and the rootfs. No changes to the reader, Wi-Fi, power policy or other measured timings.

## Changes

- **App (`src/main.c`):** removed the `S` (sync) key, the `A` settings icon/shortcut row, the server URL modal, `MODAL_SYNC`/`MODAL_SYNC_URL` (the generic busy modal is now `MODAL_BUSY`), `sync_url`/`sync_url_edit` fields, `trigger_sync()`, the `SYNC_BIN`/`SYNC_URL_FILE`/`DEFAULT_SYNC_URL` defines and the `IC_SYNC` icon. The saved-Wi-Fi notice no longer mentions `S`.
- **System:** deleted `/usr/local/bin/notbook-sync`, `/etc/notbook/sync.conf` and `sync/rsyncd.conf`; removed `rsync` from `packages/rootfs.txt` and the `sync-daemon` target from `.PHONY`. `deploy.sh` keeps `rsync` only as a system update transport.
- **Documentation:** README, ARQUITECTURA and AGENTS no longer list the `S` key, server URL or `notbook-sync`; books arrive through `notbook-web`, SMB or USB.

## Validation

- `make preview` built the app for `linux/386` and generated all 8 screenshots; the library sidebar no longer shows `Sync` or `Ajustes`.
- `make iso` built `out/notbook-x86-20261219.iso` (build `261219-0033`) with no app compiler warnings.

---

# Iteration 0.11 — automatic Wi-Fi on boot only on AC (build `261226-1600`)

On boot, Wi-Fi is brought up and connected automatically only when the unit is plugged in (AC). On battery it starts off in amber soft-off until the user turns it on with `W` or the physical switch; once on it stays active on battery and after unplugging. `W` and the physical switch keep their on/off behavior.

## Changes

- **Boot (`overlay/usr/local/bin/notbook-data-mount`, `overlay/usr/local/bin/notbook-wifi`, `overlay/usr/local/bin/notbook-wifi-off`):** restored `notbook-wifi boot-off`; `notbook-data-mount` again launches `notbook-wifi-off` in the background (`nice 19`), and the `notbook-wifi-off` wrapper again execs `notbook-wifi boot-off` (in `bbd2740` it had been left as `exit 0`, so the battery-boot app path ran but the radio/LED stayed on without association and the UI showed Wi-Fi active).
- **App (`src/main.c`):** `wifi_boot_pending` is now enabled only when `ac_state` is set at boot; on battery `wifi_boot_connect` is not called and the decision is logged. The `/run/notbook` inotify watch refreshes power/Wi-Fi state on `wifi_off`/`wifi-current` changes.
- **Documentation:** README, ARQUITECTURA and AGENTS updated with the AC/battery boot policy.
- **Deploy (`scripts/deploy.sh`):** after removing `rsync` from the rootfs, the update transport uses `ssh` + `cat` to a temporary file with atomic rename and SHA-256 verification (no remote `rsync` required).

## Validation

- `sh -n` on the modified scripts and `make iso` with no app compiler warnings; produces `out/notbook-x86-20261226.iso` (first build `261226-1600`, fixed `261226-1635` restoring `notbook-wifi-off` → `boot-off`) with `localwifi` embedded in the ISO.
- On the HP Mini with build `261226-1600` on battery, `/var/log/notbook.log` confirmed `alimentación: batería`, `wifi: arranque en batería; WiFi queda apagada hasta W/botón físico`, and no IP/`wpa_supplicant` before `W`; pressing `W` connected over Wi-Fi (`state=connected`, IP `192.168.1.121`). The test exposed that `notbook-wifi-off` was still the `exit 0` stub, leaving the LED/interface on; fixed in `eb39ff1` and build `261226-1635`.
- **Final hardware validation (build `261226-1635`):** unplugged battery boot (AC=0, 71% `Discharging`): amber LED and Wi-Fi shown off in the sidebar, no `wpa_supplicant`/IP or SSH until `W`; `W` turned it on and connected. Plugged-in reboot (AC=1, `Charging`): `/var/log/notbook.log` records `alimentación: AC`, `notbook 0.4 (261226-1635)`, `display-ready`, and Wi-Fi comes up and connects automatically (`state=connected`, IP `192.168.1.121`, `wpa_supplicant`+`udhcpc` alive, SSH reachable) without opening the selector.
