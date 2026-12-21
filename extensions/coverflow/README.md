# Cover Flow for native Music

This directory builds the Cover Flow page for the 2015 iPod nano running RetailOS 1.1.2 (39A10023). The reference for its appearance and playback behavior is v14.1-m2. The page uses the on-device music library, reads artwork by offset, renders the album wall and track list with OpenGL ES, and requests playback by track identity in the selected album queue.

**Opt-in build for reviewers.** The default resident and standard installer leave this feature disabled. This is a Music page, so it has no separate Home icon. The integration has been exercised on one 2015 nano with 39A10023. Compatibility with the 2012 model is unverified.

## Try it on an enabled build

1. Open Music from Home. Start on the Music menu, Albums, Songs or Now Playing. Hold the nano upright, then turn it sideways in either direction.
2. Swipe through albums and tap the central cover to see its tracks. Tap a track to start that album queue. The playing marker follows the player’s reported track.
3. Turn upright to return. A confirmed selection opens Now Playing. Without a selection, check that the original list still has the same scroll position. Entry from Now Playing returns to the player.

After a wake into Now Playing, the area exposed by a partial back swipe can be black until release. Reversing the swipe keeps the player open. See [device checks](DEVICE-CHECKS.md) for the tested paths and remaining gaps.

## Build and verify on a computer

Use a C11 compiler, GNU Make, GNU Arm Embedded GCC and binutils, Cargo for the bundled Silver resource compiler, and Python 3.12. From a Git checkout root, run

```sh
python3 -m venv .venv
.venv/bin/python -m pip install -r extensions/coverflow/requirements-check.txt
make -C extensions/coverflow verify PYTHON="$PWD/.venv/bin/python"
```

This runs host tests, builds the ARM page and optional resident, and tests the packaged image in Unicorn. It writes `system/silver_resident/build/coverflow/resident.hbapp` locally. No device connection is needed. For an archive without Git metadata, export `SOURCE_DATE_EPOCH` using the original commit time before running Make. Use `make -C extensions/coverflow all check` with the same interpreter for the page and host tests alone.

The ARM build produces a static page library and a link-test ELF containing the page callbacks, generated artwork and their SDK dependencies. It checks the ELF with the upstream Thumb-FP verifier. The host tests use synthetic input, including 2,000 albums, track reorder during a tap, short artwork reads and delayed playback confirmation. They run the same cover cache as the renderer, using synthetic artwork and a mock GPU upload. They compile the catalog from the same header as the ARM build. The tests also exercise gestures, orientation, track windows, card geometry, glyph cropping at the surface boundary, five-line texture composition and the Music host callback sequence. Production GL output and Music navigation require separate device tests.

The build also produces `build/coverflow-screen.bin`. Its screen, layout, event tables and empty canvas derive from the upstream `tools/screens` template, with separate resource identifiers for Cover Flow. The test opens both compiled databases and checks the screen-to-layout-to-view references and identifier separation. To build the database alone, use `make -C extensions/coverflow screen`. An existing resource compiler can be selected with `SILVERUTIL=/absolute/path/to/silverutil`.

The optional resident build selects `build/host-screens.bin`, a combined database with both the original desktop app resources and the dedicated Music page. For the resident build, set `COVERFLOW=1` and pass the same Python interpreter. Its default output directory becomes `system/silver_resident/build/coverflow`. When building the resident with `BUILD=build-ci` on the Make command line, the default image goes to `build-ci/` and the opt-in image goes to `build-ci/coverflow/`.

The resident keeps these immutable bytes for the entire session, including when an older app comes first in the catalog or the catalog is empty. A catalog refresh reuses the open database. A rebuilt resource list can register it again. Plain NanoApps builds continue to select a screen database from the app catalog. The host test runs the SDK registrar against both startup orders with simulated OS registration calls.

### Packaged image checks

To repeat just the resident build and its checks, run

```sh
make -C system/silver_resident COVERFLOW=1 check-coverflow-slot PYTHON="$PWD/.venv/bin/python"
```

This exercises the optimized ARM page with a synthetic one-song album. It checks entry, cleanup when a provider is unavailable, re-entry, and transparent clearing of a retired GL surface. Actual compositing, sound and native navigation require a device.

The packaged desktop-app test also replays a player transition over an active surface app. A hidden app stays resumable when the player slides back. If the user goes directly from the player to Home, the covered app may never receive another exit. The next completed Home icon tap retires that hidden session before checking the app catalog or starting the Music watcher. A visible app, a different view, a press without a click and a busy audio owner do not qualify. The test stops at catalog access or Music timer setup. It does not simulate an actual desktop app launch.

## Music integration

The page API lives in [coverflow.h](src/coverflow.h). The host must verify the OS build, own the originating Music page, and serialize these calls on the Music UI task.

1. Once a supported Music page is visible and its navigation has settled, the host can call `cf_page_begin`. A failed or empty library scan leaves Music in control. On success the host can present the secondary screen.
2. The host supplies raw portrait touch coordinates and a page-owned current GL context to `cf_page_draw`. The page handles both landscape orientations. It defers playback actions to `cf_page_update`, which the host calls outside the GL scene.
3. When turning upright, the update requests either the previous Music page or Now Playing. Selecting a song counts towards Now Playing once the player reports its track identity. The host retains the underlying list and handles dismissal once.
4. The host cancels queued work on cover, lock, Home or USB takeover. It signals GL context loss even if the next context uses the same address. End the page before releasing the module and destroy its page-owned GL context to reclaim textures. The next entry scans the current library.

The opt-in resident uses [music_watch.c](src/music_watch.c) and [music_host.c](src/music_host.c). A translated stock Home icon click starts a one-shot timer after normal dispatch. The icon name cannot grant entry. The initial search checks the foreground every 100 ms. Only a settled Music Home, Albums, Songs or Now Playing page permits accelerometer sampling. The initial search stops after 12 consecutive misses. Once Music has been seen, a detour through an unsupported page allows up to 60 more checks one second apart, without accelerometer reads. A Home or USB cancellation still stops the search immediately. While upright the next sample is scheduled after 300 ms. A potential landscape turn shortens this to 100 ms. An interactive back gesture on a supported page pauses sampling until the user completes or cancels it. Two consecutive readings on the same controller and same side request entry. The scan and controller factory recheck navigation, touch and physical orientation.

The page owns a separate GL child and normally requests an update every 16 ms. After 32 consecutive timer deliveries without a paint the interval increases to 160 ms. A paint restores the normal cadence. A hide notification stops the frame timer. If a paint needs a timer request to restart, it can take up to one slow interval plus scheduling delay. A preview during a synchronous push can draw without reading touches. Normal frames use the touch mailbox with a read-only first-finger fallback. The update timer services media requests outside the GL scene. The Home timer is dormant while the GL view is attached. A completed dismissal restarts the watch. A missing canvas or failed GL allocation triggers a pop only if the exact new page is still the settled top.

A pending entry can borrow the same one-shot for a 50 ms navigation or sensor retry. An early queued wake only rearms the remaining delay. The resident uses foreground sampling because Home message traffic did not establish delivery of native Music posture notices.

The watch logs CFWATCH at start, CFWAKE on the first due timer and CFMUSIC on the first supported, settled page. CFPARK records retention of a never-submitted Cover Flow controller. CFREUSE records its retrieval on a subsequent attempt. CFPUSH records a request to present a page. CFTEMPL reports the template outcome in its second value (0 missing canvas, 1 desktop canvas, 2 cache full, 3 GL child creation failed, 4 child attached, 5 binding failed). CFNOVIEW identifies a settled page missing its view. A refused withdrawal is retried while that same page remains on top, without repeating the marker. Cancellation also retires the pending page ticket if no child was attached. This lets the page release its catalog even when the template never arrived. These markers describe UI callback progress. They cannot prove successful rendering or playback.

From Now Playing, landscape entry replaces the player in its own navigation slot. Portrait restores a new player in that slot even without a song choice. This keeps the list underneath and avoids leaving a second player below a system wake transition. Transient player controls may reset. From a list, entry pushes a page and portrait pops to the original list unless a confirmed selection calls for replacing the landscape page with Now Playing. The final fade releases the texture names in the active GL context. A true exit or destruction revokes the binding and closes its timer. The catalog and scan workspace are released after in-flight callbacks return.

### Music query ownership

The stock album page can retain its title and row count while reading rows through a shared filter. A scan that clears that filter can leave the page displaying a track from a different album. Scan, fingerprint, row fetch, current-track lookup and queue selection each request their own mode-3 model on 39A10023. They release it before returning. If the provider or the private model is unavailable the query fails. There is no fallback to the player's selection.

For a device regression, play a one-track album other than the first album, enter Cover Flow from Now Playing, turn upright without selecting a song, then swipe back. Check the original row and title together. Repeat with a scrolled multi-track album and after a track choice. The host test checks the model contract. It cannot prove how a particular device shares a selection.

### Now Playing and temporary visibility changes

Destination 8 has been observed both on normal return to Now Playing and when the system covers the page. It does not identify the power button or a Home gesture. A requested close completes normally. An unsolicited exit to that destination ends the current session, releases its catalog and scratch storage, and resumes the ordinary Music watcher. A held landscape pose cannot open a second page. A fresh upright-to-landscape turn on any supported, settled Music controller starts a new session.

A visibility change alone can still be temporary. It cancels touch and playback requests and drops the GL texture bank. A returning view can paint a cache-only track preview during a back gesture. It waits for the settled page and finger release to reclaim input.

The resident tracks up to eight cached Music canvases separately. A new turn can reuse a canvas while an older controller still sits below Now Playing. Each canvas keeps up to eight pending controller identities in return order, independent of its current drawing session. Reusing the same controller address invalidates the stale identity. A full history rejects a further binding. If presentation replaced the player but no view attached, the watcher makes one attempt to restore the player slot before using the fallback pop. After a missing view is withdrawn, the watch waits for a fresh upright-to-landscape turn. A cancelled watch stays stopped.

A retired GL surface clears to transparent black across the full canvas. It releases the catalog on exit and never queries it or handles input during a preview. Once a back gesture has completed, removal of a settled retired page uses a snap transition. A normal portrait return keeps the usual slide.

On a 2015 nano, the tester entered from Now Playing, put the display to sleep, woke the player and held it upright. The player followed a partial back swipe and returned on reversal. Completing the swipe showed the list immediately without a second slide. The exposed area behind the moving player stayed black until release. A transparent GL surface lets the moving player show through, but the native list is still one page below the retired controller.

A show or a paint exposing the settled retired page schedules a check after 16 ms. The timer reads the shared touch snapshot during a player back gesture or while the retired page settles. A held finger delays withdrawal without consuming the retry budget. Checks run every 32 ms during contact and slow to 250 ms after about 2.5 seconds. After release, the timer waits 16 ms for a reversal and checks the top again. If the mailbox is unavailable, native navigation state still gates withdrawal.

The foreground watcher preserves its search budget while the exact pending preview is visible. Ordinary failed checks back off to one second and stop after 24 attempts per visibility cycle. Hiding the view resets the budget. After timeout, a fresh paint of the settled retired top can renew it. Only a matching settled page can be popped. No pop runs inside a paint or show callback.

Other interruptions suspend the foreground watcher. It retains the Home receiver for a possible return through the same child. A successful withdrawal resumes foreground sampling. The user must turn upright before a fresh landscape turn can enter again. Cancellation, a new launch or destruction while waiting revokes the old registration. If a successful withdrawal leaves another retired page on the same canvas, the ordinary foreground timer checks the next settled top. This handles a cached view which stays visible without another show or paint. Each callback may withdraw only the exact last retired page, one per UI turn. A normal Music page, an unrelated settled page, destruction or cancellation ends the continuation. The first withdrawal still requires show or paint. Test three consecutive wake cycles without returning to the song list between them, then swipe back just once. Check that the list responds and a fresh turn works.

The host passes the physical landscape direction immediately before push. The first drawable frame uses its own valid sample or falls back to that direction if the sample is ambiguous. Later direction changes retain the usual touch-aware delay. The 200 ms entry fade starts after the first frame prepares its textures. The elapsed time saturates after the portrait-exit guard so a long-running session can cross the uptime counter wrap without replaying the fade.

Before the first touch, an idle paint can prepare one upcoming caption or cover after the 600 ms entry guard. The next paint skips preparation. Visible work takes priority. Starting at either end prepares up to three album changes, while a middle start prepares up to two in each direction. Only empty slots in the existing banks are used. An unavailable thumbnail can be retried when it becomes visible. Preparation stops on touch, a turn, exit or after 2.5 seconds of accumulated page time. This moves some work earlier even if the user never browses. A read already in progress can still delay input.

Cover decoding and GL upload share an aligned 128 KiB workspace with the catalog scanner. The first scan allocates it. A failed first scan and page exit both release it. Artwork reads expand RGB565 rows in place and pad the edges for linear sampling. Text uploads borrow the same workspace after thumbnail use. Silver retains a separate 256 × 38 ARGB surface for drawing individual lines. Multiline titles are assembled into the 256 × 128 packed upload tile. The backing pixels remain valid throughout the lifetime of the graphics context.

## Experimental build and remaining checks

From the checkout root, build the optional wrapped slot locally with `make -C system/silver_resident COVERFLOW=1 coverflow-slot PYTHON="$PWD/.venv/bin/python"`. The output is `system/silver_resident/build/coverflow/resident.hbapp`. A clean source export without Git metadata needs `SOURCE_DATE_EPOCH` set to the source commit timestamp. Keep the normal build in its own output directory. This target does not install anything.

The host tests use synthetic controllers. Verify the actual tap string and delivery of Home timer messages while Music owns the screen, synchronous presentation of the dedicated template, touch handoff, and lock/wake navigation on hardware. Entry from a non-icon route or after a long stay on an unsupported controller can miss the watch. Test double-click Home and swipe back separately from sleep and wake. Confirm the same album and row remain selected, with no stale tap or blank screen. Check that a real Home exit cannot resurrect an old page. Check that repeated exits release GL resources even when the final fade is interrupted.

A successful controller factory call returns a caller-owned object until navigation takes it. If a new touch, a turn or a navigation change cancels entry in that window, the resident can hold one unsubmitted Cover Flow controller. Its resource IDs are fixed and the factory takes no parent. The next eligible attempt opens a fresh catalog, checks the foreground page, posture and touch again, and takes the controller out of the slot before submission. It never reuses a submitted controller this way. If the user never returns, the unused controller can remain allocated until reboot.

There is no verified release operation for a rejected native Now Playing controller. The resident cannot assume a player stays valid for a later track. In that case it logs CFDECL and blocks further Cover Flow entry until reboot. See [device checks](DEVICE-CHECKS.md) for retry coverage and remaining limitations.

## Performance comparisons for device acceptance

Use the same device and library for both comparisons. Compare stock NanoApps 1.1.5 with the integrated candidate while Cover Flow is closed for native Music responsiveness, audio continuity and the largest free heap block. Compare v14.1-m2 with the candidate for first landscape entry after boot, immediate second entry after a portrait exit, swipe frame times, and the largest free heap block before entry and after exit. Use the same album and measure rotation to the first usable frame in both runs. Check a five-line callout with mixed Chinese, Japanese and English for baseline alignment, clipping and final-line ellipsis. During a partial swipe, verify that neither pose sampling nor a page push occurs until cancellation or completion. ELF section sizes and the synthetic catalog benchmark describe different quantities from these device measurements.

### Idle heap observation on one 2015 nano

These readings predate the back-swipe preview fix. Both runs used the same 17-album, 196-track library and the same small ABI 2
surface app. After each step, the tester opened the meter from Home. It waited
one second and took nine paired SDK readings at least 250 ms apart. The table
shows medians in bytes with the meter loaded, with playback off.

| Checkpoint | Stock 1.1.5 free | Cover Flow enabled free | Difference | Largest block on both |
| --- | ---: | ---: | ---: | ---: |
| First app after boot | 8,009,416 | 7,862,616 | −146,800 | 4,194,304 |
| After visiting Albums in portrait | 6,923,620 | 6,776,380 | −147,240 | 4,194,304 |

The opt-in image spanned 147,324 more bytes than stock. Its observed idle cost
was close to that difference at both checkpoints. After two and six landscape
visits, total free memory on the enabled build was 6,741,708 and 6,737,528
bytes respectively. The largest block stayed at 4 MiB. On stock, a second
portrait visit alone changed total free memory by +9,812 bytes.

These are single runs on one device. The readings include app switching and
system caches. They cannot establish a per-visit leak rate, peak usage while
drawing, or frame timing.
