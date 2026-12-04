// headroom · version.h — the one place the version string lives in code.
// When it changes, change headroom.rc (FILEVERSION and the two strings) and
// headroom.manifest (assemblyIdentity) in the same commit.
#pragma once

namespace headroom {

constexpr const char* kVersion = "0.1.11";

// What exists, in a phrase. It changes with the first stage that lands (docs/ROADMAP.md).
constexpr const char* kStage = "stage 1 (the CPU core) is done; stage 2 (the memory ladder, the disk watch) is in, its memory item not yet met; the emergency blow is fired from the tray, by hand";

constexpr const char* kPurpose =
    "foreground-first resource governor for Windows 11: heavy background process trees go into a "
    "bucket that runs at lower priority on fewer cores, under ceilings for CPU, disk and RAM (VRAM: planned)";

}  // namespace headroom
