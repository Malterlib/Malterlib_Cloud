// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>

#include "../Malterlib_Cloud_App_AppManager_ProcessLauncher.h"
#include "Malterlib_Cloud_App_AppManager_AppleContainerSystem.h"
#include "Malterlib_Cloud_App_AppManager_ColimaSystem.h"
#include "Malterlib_Cloud_App_AppManager_ContainerRuntime.h"

namespace NMib::NCloud::NAppManager
{
	struct CContainerOptions
	{
		CContainerRuntime m_Runtime;
		CStr m_EnvironmentName;
		CStr m_ContainerName;
		CStr m_Owner; /// The label of the containers that this AppManager created for the environment
		CStr m_Image;
		TCActor<CProcessLauncherActor> m_Launcher;
		TCActor<CColimaSystemActor> m_ColimaSystem;
#ifdef DPlatformFamily_macOS
		TCActor<CAppleContainerSystemActor> m_AppleContainerSystem;
#endif
	};

	// Manages the runtime container, which can survive environment starts and AppManager restarts. Hold the shared runtime use when an
	// operation requires it.
	struct CContainerActor : public CActor
	{
		CContainerActor(CContainerOptions &&_Options);

		TCFuture<CStr> f_Find();
		TCFuture<CStr> f_GetOwnID();
		TCFuture<void> f_PullImage();
		TCFuture<void> f_CancelPull();
		TCFuture<void> f_Stop();
		TCFuture<void> f_Kill();
		TCFuture<void> f_CheckOwner();
		TCFuture<bool> f_HasImage();
		TCFuture<void> f_Remove();
		TCFuture<void> f_RemoveOwn(CStr _ContainerName);
		TCFuture<void> f_RemoveNamed(CStr _ContainerName);

	private:
		struct CFoundContainer
		{
			CStr m_ID; /// Empty when there is no container with the name.
			bool m_bOwn = false;
		};

		using CLaunchResult = CProcessLaunchActor::CSimpleLaunchResult;

		static CStr fsp_FailureText(TCAsyncResult<CLaunchResult> const &_Result);

		TCFuture<bool> fp_IsSystemStopped();
		TCFuture<CFoundContainer> fp_Inspect(CStr _ContainerName);
		TCFuture<CStr> fp_OwnContainer(CStr _ContainerName);
		TCFuture<CLaunchResult> fp_RunShortCommand(TCVector<CStr> _Arguments, CStr _LogName, fp64 _Timeout = CProcessLauncherActor::mc_ShortCommandTimeout);
		TCFuture<CLaunchResult> fp_RunCommandEndedAtShutdown(TCVector<CStr> _Arguments, CStr _LogName);
		CProcessLaunchActor::CSimpleLaunch fp_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const;

		CContainerOptions const mp_Options;
		CStr const mp_PullID = fg_RandomID();
		bool mp_bPullCanceled = false;
	};
}
