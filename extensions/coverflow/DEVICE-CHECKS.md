# Music integration checks

## What was tested

The tester used one 2015 iPod nano running RetailOS 1.1.2 (39A10023). Its library contained 17 albums and 196 tracks before the sync check. Host tests separately use synthetic catalogs with up to 2,000 albums. They do not measure display timing or audio continuity.

| Build | Test | Result |
| --- | --- | --- |
| Instrumented recovery | Cancel the first entry after controller creation, turn upright and enter again twice in the same Music session | The log showed one retained controller and a successful retry. The tester confirmed both subsequent entries worked. |
| Instrumented recovery | Play music, enter landscape, sleep for about 30 seconds and wake | The tester reported normal music, display and touch on wake. |
| Idle preparation | Enter from Music Home with 19 albums and 198 songs, drag back and forth three times, return upright and repeat | The tester reported a large improvement. Neither first pass showed the two long holds seen in the earlier recording. |
| Covered-app fix | While playing, open Reader, double-click Home to show Now Playing, then press Home once and tap Files | Files failed on the preview build. It opened with the fix. |
| Covered-app fix | Repeat the same steps, opening Music directly instead of Files | Turning sideways on Music Home opened Cover Flow. |
| Covered-app fix | Double-click Home in Reader and swipe back from Now Playing | Reader responded to page turns and playback continued. |
| Covered-app fix | Swipe quickly, hold still for about half a second, then release | Covers and titles appeared while the finger was still down. |
| Covered-app fix | Hold a truncated mixed-script track title, slide to another row, then release while a different track plays | The bubble showed the title ending, followed the finger and disappeared on release. Playback did not switch. |
| Covered-app fix | Open Cover Flow, leave Music, add two single-track ALAC albums via Windows iTunes, eject and reopen Music without rebooting or entering Disk Mode | Both Music and Cover Flow showed both new albums. Glass Garden 17 had a placeholder and Glass Garden 18 showed its triangle artwork. |
| Covered-app fix | Select Garden Bells 18 in landscape after the sync and turn upright during playback | Audio started, the blue playing marker appeared on the selected row and Now Playing showed Garden Bells 18. |
| Preview fix | Play a song, enter landscape from Now Playing, sleep, wake and drag back halfway | The player follows the finger. Reversing the drag keeps Now Playing. The exposed area stays black. |
| Preview fix | Complete the drag after one wake, then repeat after three successive wake cycles | One complete swipe returns to the list without a second slide. |
| Preview fix | Return to a scrolled Albums list after entering from both landscape orientations | Position and touch were preserved. |
| Preview fix | Choose a middle track in landscape with shuffle disabled, return to portrait, then advance once | Audio, playing marker, Now Playing title and the next track in the album agreed. |
| Preview fix | Switch through Home and Files, then reopen Music | Audio continued and landscape entry worked again. |
| Earlier integration | Enter from Music Home in both orientations and turn upright | Entry and re-entry worked. |
| Earlier integration | Return from Now Playing to a one-track album and a scrolled multi-track album | The album title, rows and scroll position were preserved after switching to private queries. |
| Earlier integration | Return to Albums, wake while paused, and double-click Home while playing | Albums retained its position, pause survived sleep, and the player returned to the list with audio continuing. |
| Earlier integration | Compare idle heap with the unmodified 1.1.5 resident | See [measurements and limitations](README.md#idle-heap-observation-on-one-2015-nano). |

The two sync tracks had identical audio. The marker and portrait title distinguished the selection. This run covered additions on re-entry. It did not test deletions, changes to existing artwork or a macOS sync.

On the preview build, the tester reported no major stall on first entry or re-entry, but noticed occasional dropped frames during horizontal dragging and deceleration. No frame times were measured. The cause and frequency remain unknown.

The earlier integration had different wake handling. Its heap observations and individual test results are historical comparisons. A test on one device does not establish compatibility with other firmware or models.

## Recovery and idle checks

A local diagnostic build deliberately cancelled one eligible entry after controller creation. The log showed the same unsubmitted screen being taken on the second attempt and a view attaching on both the second and third attempts. This confirms one controlled retry in the same Music session. Longer delays, leaving Music before retry and real interruptions during factory work still need on-device checks. The public code omits the test trigger and activity counters.

Across 33 complete observation intervals between the player covering the page and the next entry, the orientation watcher sampled 197 times. There were no Cover Flow frame updates or draws in those 71.41 seconds. These intervals extend beyond the reported sleep period. The log lacks a backlight signal and cannot establish the screen-off sampling rate or battery impact. The zero counts do not exercise the slower timer path, which requires continued timer delivery without paints.

## Repeat on a candidate

Record the exact build, model, firmware, library size, shuffle setting and audio output. Keep personal identifiers, music files and library databases out of the report.

1. Start from the Music icon after reboot. Scroll Albums, note the first visible row, enter landscape on both sides and turn upright after each entry. Check the row, touch response and any visible delay.
2. With shuffle off, choose a middle track from a multi-track album in landscape. Check audible playback, the playing marker, the Now Playing title on return to portrait, and the next track in the original album order.
3. Return Home, open another app and return to Music. Check audio continuity and fresh entry.
   For a sync check, open Cover Flow once and leave Music. Use the device’s usual music library to add two distinct albums, one with artwork and one without. Eject normally. Avoid rebooting or entering Disk Mode throughout the check. Confirm both albums and their artwork in Music first, then in landscape. Select the track with artwork, check audio and the playing marker, and turn upright to verify the title. If Music lacks an album, record that separately and leave its Cover Flow refresh result open.
4. Repeat the wake and swipe checks above. Check both completion and cancellation. Compare the exposed background separately from the final destination.
5. Test a long mixed-script title, including the fifth line and truncation. Check artwork fallback with an album lacking a thumbnail.
6. With music playing, open a surface app and double-click Home to reach Now Playing. First swipe back and check interaction in that app. Repeat, but press Home once from Now Playing and open a different app. Repeat again, opening Music first and turning sideways.

## Performance comparison

Two external recordings on the same nano after the Windows sync started with the same cover. On the covered-app build, the first sustained drag contained two intervals of about 267 ms each with little visible change while the finger kept moving. The next five passes peaked at about 50 ms. With idle preparation, the longest such intervals on the first pass of each visit were about 33 ms and 17 ms. None of the 12 sampled passes exceeded 50 ms. The second visit showed cover motion about 0.38 seconds after the entry slide finished.

Both recordings were close to 60 fps. Measurements used presentation timestamps, a 368 × 207 aligned screen crop and a mean absolute difference below 2.5 gray levels between consecutive frames in the upper cover area. The samples exclude initial contact and pauses at reversals. The new first passes were faster. These runs cannot isolate the contribution of preparation, establish cold-cache behavior on re-entry or measure touch latency.

Keep the device, library, album, posture sequence and playback state fixed. Compare ordinary Music with the unmodified 1.1.5 resident. Compare landscape browsing with a previously tested implementation on the same device. Use separate runs for first entry after reboot and immediate re-entry. Report the measurement method, number of runs, and any missing observations.

For an external recording, time the turn to the first recognizable center cover and separately to the first visible response to a drag. Record camera frame rate and use actual presentation timestamps. Visible frame intervals during a sustained drag describe the recording and display together. Do not infer GPU throughput from the timer interval, fade duration or video frame rate.
