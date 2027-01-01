// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ActorFunctor>
#include <Mib/Concurrency/ConcurrencyManager>

#include "../Malterlib_Cloud_App_AppManager_ProcessLauncher.h"

namespace NMib::NCloud::NAppManager
{
	inline constexpr ch8 const *gc_pEnvironmentVMDataVolumeName = "MalterlibData";

#ifdef DPlatformFamily_macOS
	NConcurrency::TCFuture<NStr::CStr> fg_RunDiskTool(NConcurrency::TCActor<CProcessLauncherActor> _Launcher, NStr::CStr _Executable, NContainer::TCVector<NStr::CStr> _Arguments);
	auto fg_CreateEnvironmentVMDataDisk
		(
			NConcurrency::TCActor<CProcessLauncherActor> _Launcher
			, NStr::CStr _ImagePath
			, uint64 _SizeGB
			, NConcurrency::TCActorFunctor<NConcurrency::TCFuture<void> ()> _fCheckAborted
			, fp64 _MaxStepSeconds = 1.0
		)
		-> NConcurrency::TCFuture<void>
	;
#endif
}
