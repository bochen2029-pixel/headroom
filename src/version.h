// headroom · version.h — the one place the version string lives in code.
// When it changes, change headroom.rc (FILEVERSION and the two strings) and
// headroom.manifest (assemblyIdentity) in the same commit.
#pragma once

namespace headroom {

constexpr const char* kVersion = "0.1.7";

// What exists, in a phrase. It changes with the first stage that lands (docs/ROADMAP.md).
constexpr const char* kStage = "stage 1: CPU priority and the fence for what `headroom run` starts and, with act on, for what the classifier calls heavy";

constexpr const char* kPurpose =
    "foreground-first resource governor for Windows 11: heavy background process trees go into a "
    "bucket that runs at lower priority on fewer cores, under ceilings for CPU, disk, RAM and VRAM";

}  // namespace headroom
