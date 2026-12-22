// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager_ProcessLauncher.h"

namespace NMib::NCloud::NAppManager
{
	using namespace NConcurrency;
	using namespace NProcess;

	// Use a process group so shutdown can reach descendants. Callers must also check the earlier distributed app stopping flag
	// where a late launch could leave partial work.
	auto CProcessLauncherActor::f_LaunchEndedAtShutdown(CLaunch _Launch) -> TCFuture<CLaunchResult>
	{
		if (mp_bLaunchesEnded)
			co_return DMibErrorInstance("The AppManager is shutting down");

		// Use the process group to reach descendants after their parent exits.
		_Launch.m_Params.m_bCreateNewProcessGroup = true;

		TCActor<CProcessLaunchActor> LaunchActor = fg_ConstructActor<CProcessLaunchActor>();

		uint64 iLaunch = ++mp_iLaunch;
		mp_LaunchesEndedAtShutdown[iLaunch] = LaunchActor;
		auto RemoveLaunch = g_OnScopeExit / [this, iLaunch]
			{
				mp_LaunchesEndedAtShutdown.f_Remove(iLaunch);
			}
		;

		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(_Launch)).f_Wrap();

		co_await fsp_DestroyLaunch(fg_Move(LaunchActor));

		if (!Result)
			co_return Result.f_GetException();

		co_return fg_Move(*Result);
	}

	TCFuture<void> CProcessLauncherActor::f_EndLaunches()
	{
		mp_bLaunchesEnded = true;
		fsp_TerminateProcessTrees(mp_LaunchesEndedAtShutdown);

		co_return {};
	}

	TCFuture<void> CProcessLauncherActor::fp_Destroy()
	{
		mp_bLaunchesEnded = true;

		TCFutureVector<void> Destroys;
		fsp_TerminateProcessTrees(mp_LaunchesEndedAtShutdown);
		for (auto &LaunchActor : mp_LaunchesEndedAtShutdown)
			fsp_DestroyLaunch(LaunchActor) > Destroys;

		co_await fg_AllDone(Destroys).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the process launches");

		co_return {};
	}

	TCFuture<void> CProcessLauncherActor::fsp_DestroyLaunch(TCActor<CProcessLaunchActor> _LaunchActor)
	{
		co_await fg_Move(_LaunchActor).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the process launch");

		co_return {};
	}

	void CProcessLauncherActor::fsp_TerminateProcessTrees(CLaunchActors const &_LaunchActors)
	{
		for (auto &LaunchActor : _LaunchActors)
			fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end a process launch");
	}
}
