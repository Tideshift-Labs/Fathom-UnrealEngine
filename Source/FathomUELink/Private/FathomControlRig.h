#pragma once

// Compatibility header: detect the correct ControlRig Blueprint header.
// - UE 5.5, 5.6: ControlRigBlueprint.h
// - UE 5.7+:     ControlRigBlueprintLegacy.h (UControlRigBlueprint is still a UBlueprint)
// Without either, ControlRig-specific auditing is compiled out and ControlRig
// assets are audited through the generic Blueprint path.

#if __has_include("ControlRigBlueprint.h")
	#include "ControlRigBlueprint.h"
	#define FATHOM_HAS_CONTROLRIG_BLUEPRINT 1
#elif __has_include("ControlRigBlueprintLegacy.h")
	#include "ControlRigBlueprintLegacy.h"
	#define FATHOM_HAS_CONTROLRIG_BLUEPRINT 1
#else
	#define FATHOM_HAS_CONTROLRIG_BLUEPRINT 0
#endif
