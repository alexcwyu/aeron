# Native adaptations folded in from the aeron-rust build overlay

Part of `1.53.3-patch.5` (2026-11-01), on `patch/1.53.3-consolidated`.

## What

Two commits over `1.53.3-patch.4` add 60 files and replace 67:

| Commit | Change |
|---|---|
| `3cacab1aab` | The 57 SBE C headers that Gradle generates from the archive schema (SBE-Tool 1.40.2) are committed under `aeron-archive/src/main/c/sbe`, and `aeron-archive/src/main/c/CMakeLists.txt` uses them, so a native-only build needs no JDK or Gradle. |
| `ed9afb8a13` | Allocation-failure checks, input validation and failure-path cleanup in the client, driver and archive client C sources; the `DEDICATED_SENDER_INVOKED` driver threading mode; three native failure suites (`native_failure_test.cpp`, `native_archive_failure_test.cpp`, `aeron_driver_sender_shutdown_test.cpp`) and new cases in the existing suites; the matching `CMakeLists.txt` and `build.gradle` changes. |

## Why

The aeron-rust wrappers previously applied these as a hash-pinned overlay on
top of `1.53.3-patch.4` at build time. Folding them into the fork removes the
overlay, so a clone builds and tests exactly the tree the wrappers use.

## Evidence

The resulting tree (1781 files) was compared file by file, content and
executable bit, with the tree the overlay staged from `1.53.3-patch.4`: no
difference. The behaviour of each change is covered by the suites listed above
and by the aeron-rust deviation registry (`docs/html/deviation.html` in that
repository).
