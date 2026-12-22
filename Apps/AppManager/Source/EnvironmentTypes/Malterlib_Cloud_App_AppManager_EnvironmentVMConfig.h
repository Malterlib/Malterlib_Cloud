// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Virtualization/VirtualMachine>

#include "Malterlib_Cloud_App_AppManager_EnvironmentActor.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVMDataDisk.h"

namespace NMib::NCloud::NAppManager
{
	inline constexpr uint32 gc_EnvironmentVMAgentHostPort = 19788; /// Host virtio socket port that forwards VM guest connections to the environment listen address.

	CStr fg_GenerateVMMACAddress();
	NVirtualization::CVirtualMachineConfig fg_BuildEnvironmentVMConfig(CEnvironmentInstanceConfig const &_Instance);
	TCFuture<NVirtualization::CMacOSGuestProvisioning> fg_LoadVMImageProvisioning(CStr _BundleDirectory);

#ifdef DPlatformFamily_macOS
	CEJsonSorted fg_BuildVMWindowConfig(NVirtualization::CVirtualMachineConfig const &_Config, CStr const &_Backend, CStr const &_Title);
	NVirtualization::CVirtualMachineConfig fg_ParseVMWindowConfig(CEJsonSorted const &_Params, NVirtualization::EVirtualizationBackend &o_Backend, CStr &o_Title);
#endif
}
