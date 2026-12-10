#pragma once

#include <Headers/kern_patcher.hpp>

// Runtime D3cold for a parked discrete GPU through the firmware's ACPI power resources (_PR3/_PR0 on the
// dGPU's PCIe root port), the mechanism Linux amdgpu calls BOCO. Nothing here is vendor specific.
//
// `sudo sysctl debug.dgpu_power=0` detaches the dGPU branch from IOKit and turns its power resources off;
// `=1` turns them on and re-enumerates the branch. Reading reports -1 unavailable, 0 off, 1 on, 2 busy/mixed.
// Boot argument `-rmbdgpuoff` powers the branch off automatically once it has been found.

// Resolves the ACPICA entry points from AppleACPIPlatform (macOS's IOACPIPlatformDevice::evaluateObject
// cannot return reference packages such as _PR3).
bool resolveDiscreteGpuAcpi(KernelPatcher &patcher, size_t index);
bool startDiscreteGpuPower();
