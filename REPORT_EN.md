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
> notas"). The current code has no notes implementation or note autosave path;
> it was not reintroduced. README still contains old notes references (`N`,
> `/data/notes`).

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
  `cache/<id>.<fs>-<lh>-t<theme>-v1.accel`.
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
