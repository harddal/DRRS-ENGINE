#pragma once

#include "ConstraintTypes.h"

// ---------------------------------------------------------------------------
// The per-type constraint settings, as ImGui widgets. One widget for the tool
// gun menu, the editor's Constraint Tool panel and the ConstraintComponent
// inspector, so a new tunable is a one-place change.
//
// Edits 'desc' in place with the TOOL GUN's semantics: a rope's 'length' is the
// slack added to the span, a hydraulic's 'length2' how far it extends. Frames
// are never touched. Call inside an ImGui window; returns true if anything
// changed this frame.
// ---------------------------------------------------------------------------

enum ConstraintSettingsFlags
{
	CSF_NONE      = 0,
	CSF_NO_KEYS   = 1 << 0, // hide the key pickers (the caller draws its own, or has none)
	CSF_KEYS_FOLD = 1 << 1, // keys under a collapsed "Player keys" header (authored constraints)
};

bool drawConstraintSettings(ConstraintDesc& desc, int flags = CSF_NONE);

// One-line description of what a type does and how its clicks are read.
const char* constraintHelp(int type);

// Menu order shared by every type picker: GMod's constraint tab, roughly.
extern const int kConstraintMenuOrder[CT_COUNT];

// A type picker in menu order. Returns true when the type changed.
bool drawConstraintTypeCombo(const char* label, int& type);
