// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager_ProcessLauncher.h"

namespace NMib::NCloud::NAppManager
{
	using namespace NConcurrency;
	using namespace NProcess;
	using namespace NStr;

	CStr CProcessLauncherActor::fs_PathWithLocalTools(CStr const &_Path)
	{
		CStr Path = _Path;
		for (auto &Directory : {gc_Str<"/usr/local/bin">.m_Str, gc_Str<"/opt/homebrew/bin">.m_Str})
		{
			if (Path.f_Find(Directory) < 0)
				Path = Directory + ":" + Path;
		}

		return Path;
	}

	// Use a process group so shutdown can reach descendants. Callers must also check the earlier distributed app stopping flag
	// where a late launch could leave partial work.
	auto CProcessLauncherActor::f_LaunchEndedAtShutdown(CLaunch _Launch) -> TCFuture<CLaunchResult>
	{
		co_return co_await fp_LaunchEndedAtShutdown(fg_Move(_Launch), ++mp_iLaunch);
	}

	auto CProcessLauncherActor::f_LaunchCancelable(CLaunch _Launch, CStr _CancelID) -> TCFuture<CLaunchResult>
	{
		uint64 iLaunch = ++mp_iLaunch;
		mp_CancelableLaunches[_CancelID] = iLaunch;
		auto RemoveCancel = g_OnScopeExit / [this, _CancelID]
			{
				mp_CancelableLaunches.f_Remove(_CancelID);
			}
		;

		co_return co_await fp_LaunchEndedAtShutdown(fg_Move(_Launch), iLaunch);
	}

	TCFuture<void> CProcessLauncherActor::f_CancelLaunch(CStr _CancelID)
	{
		auto *pLaunchID = mp_CancelableLaunches.f_FindEqual(_CancelID);
		if (!pLaunchID)
			co_return {};

		if (auto *pLaunchActor = mp_LaunchesEndedAtShutdown.f_FindEqual(*pLaunchID))
			co_await fg_TempCopy(*pLaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree);

		co_return {};
	}

	auto CProcessLauncherActor::fp_LaunchEndedAtShutdown(CLaunch _Launch, uint64 _iLaunch) -> TCFuture<CLaunchResult>
	{
		if (mp_bLaunchesEnded)
			co_return DMibErrorInstance("The AppManager is shutting down");

		// Use the process group to reach descendants after their parent exits.
		_Launch.m_Params.m_bCreateNewProcessGroup = true;

		TCActor<CProcessLaunchActor> LaunchActor = fg_ConstructActor<CProcessLaunchActor>();

		mp_LaunchesEndedAtShutdown[_iLaunch] = LaunchActor;
		auto RemoveLaunch = g_OnScopeExit / [this, _iLaunch]
			{
				mp_LaunchesEndedAtShutdown.f_Remove(_iLaunch);
			}
		;

		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(_Launch)).f_Wrap();

		co_await fsp_DestroyLaunch(fg_Move(LaunchActor));

		if (!Result)
			co_return Result.f_GetException();

		co_return fg_Move(*Result);
	}

	// At launch, limit the command timeout to the remaining shutdown time if a deadline is set. Request process-tree termination if the wait fails.
	auto CProcessLauncherActor::f_LaunchShortCommand(CLaunch _Launch, fp64 _Timeout) -> TCFuture<CLaunchResult>
	{
		_Launch.m_Params.m_bCreateNewProcessGroup = true;

		if (mp_DeadlineStart.f_IsValid())
			_Timeout = fg_Min(_Timeout, fg_Max(mp_DeadlineSeconds - mp_DeadlineStart.f_GetTime(), fp64(0.001)));

		TCActor<CProcessLaunchActor> LaunchActor = fg_ConstructActor<CProcessLaunchActor>();

		uint64 iLaunch = ++mp_iLaunch;
		mp_ShortCommands[iLaunch] = LaunchActor;
		auto RemoveLaunch = g_OnScopeExit / [this, iLaunch]
			{
				mp_ShortCommands.f_Remove(iLaunch);
			}
		;

		CStr Command = _Launch.m_LogName;
		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(_Launch))
			.f_Timeout(_Timeout, "Timed out after {} seconds running '{}'"_f << _Timeout << Command)
			.f_Wrap()
		;

		if (!Result)
			co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end a command that timed out");

		co_await fsp_DestroyLaunch(fg_Move(LaunchActor));

		if (!Result)
			co_return Result.f_GetException();

		co_return fg_Move(*Result);
	}

	TCFuture<void> CProcessLauncherActor::f_SetShortCommandDeadline(NTime::CStopwatch _Start, fp64 _Seconds)
	{
		mp_DeadlineStart = _Start;
		mp_DeadlineSeconds = _Seconds;

		co_return {};
	}

	TCFuture<void> CProcessLauncherActor::f_CheckLaunchesNotEnded()
	{
		if (mp_bLaunchesEnded)
			co_return DMibErrorInstance("The AppManager is shutting down");

		co_return {};
	}

	TCFuture<void> CProcessLauncherActor::f_EndLaunches()
	{
		mp_bLaunchesEnded = true;
		fsp_TerminateProcessTrees(mp_LaunchesEndedAtShutdown);

		co_return {};
	}

	// A short command started before shutdown can have a longer timeout. End remaining commands after the force-stop waits.
	TCFuture<void> CProcessLauncherActor::f_EndShortCommands()
	{
		fsp_TerminateProcessTrees(mp_ShortCommands);

		co_return {};
	}

	TCFuture<void> CProcessLauncherActor::fp_Destroy()
	{
		mp_bLaunchesEnded = true;

		TCFutureVector<void> Destroys;
		for (auto *pLaunchActors : {&mp_LaunchesEndedAtShutdown, &mp_ShortCommands})
		{
			fsp_TerminateProcessTrees(*pLaunchActors);
			for (auto &LaunchActor : *pLaunchActors)
				fsp_DestroyLaunch(LaunchActor) > Destroys;
		}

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
