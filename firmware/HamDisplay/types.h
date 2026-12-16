// Types used in function signatures. They live here because the Arduino build
// writes its function declarations above everything in the .ino file.
#pragma once
#include <stdint.h>

enum AlertKind : uint8_t { AL_WATCH, AL_TEN, AL_STORM, AL_BLACKOUT, AL_SAT, AL_TEST, AL_KINDS };
