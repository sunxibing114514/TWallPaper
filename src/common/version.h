// Single source of truth for the version stamp. app.rc, the Host's welcome payload and the Settings
// client's hello all used to spell the number out separately, so a release could (and did) ship with
// "1.0.2" still reported by the UI while the release page said something else.
//
// A plain macro header on purpose: rc.exe consumes this file too, so nothing C++-specific may appear
// here. Bump TW_VERSION_* and nothing else.
#ifndef TW_VERSION_H
#define TW_VERSION_H

#define TW_VERSION_MAJOR 1
#define TW_VERSION_MINOR 0
#define TW_VERSION_PATCH 5

// "<major>.<minor>.<patch>"
#define TW_VERSION "1.0.5"
// The four-field form the VERSIONINFO resource wants.
#define TW_VERSION_FILE "1.0.5.0"
// Wide form for concatenating into a UI string. Unused (and harmless) in the resource compiler.
#define TW_VERSION_W L"1.0.5"

#endif  // TW_VERSION_H
