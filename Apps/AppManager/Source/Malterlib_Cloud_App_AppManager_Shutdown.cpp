// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager_Shutdown.h"
#include "Malterlib_Cloud_App_AppManagerApp.h"

namespace NMib::NCloud
{
	// The remote hosts are killed when the budget ends. The rest of the time is for the teardown that follows, before the service manager
	// kills the daemon.
	fp64 fg_AppManager_ShutdownBudget(fp64 _MaxShutdownTime)
	{
		return _MaxShutdownTime - fg_Min(fp64(60.0), _MaxShutdownTime / 3.0);
	}
}

namespace NMib::NCloud::NAppManager
{
	using namespace NConcurrency;

	CShutdownController::CShutdownController()
		: mp_Launcher(fg_ConstructActor<CProcessLauncherActor>())
	{
	}

	void CShutdownController::f_BeginShutdown(fp64 _Budget)
	{
		fp_StartDeadlines(_Budget);
		mp_bShuttingDown = true;
	}

	void CShutdownController::f_BeginDestroy(fp64 _Budget)
	{
		if (!mp_Stopwatch.f_IsValid())
			fp_StartDeadlines(_Budget);
	}

	void CShutdownController::fp_StartDeadlines(fp64 _Budget)
	{
		mp_Budget = _Budget;
		mp_Stopwatch.f_Start();

		mp_Launcher(&CProcessLauncherActor::f_SetShortCommandDeadline, mp_Stopwatch, fp_ForceStopDeadline())
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to set the deadline of commands at shutdown")
		;
	}

	void CShutdownController::f_EndLaunches()
	{
		mp_bRefusesLaunches = true;
		mp_Launcher(&CProcessLauncherActor::f_EndLaunches) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the process launches at shutdown");
	}

	// Force-stops can still need short commands. End them after the force-stop waits.
	void CShutdownController::f_EndShortCommands()
	{
		mp_Launcher(&CProcessLauncherActor::f_EndShortCommands) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the commands at shutdown");
	}

	// Abort currently registered work. Callers must check f_RefusesLaunches before starting work that would register after this pass.
	void CShutdownController::f_AbortWork()
	{
		auto Aborts = fg_Move(mp_Aborts);
		for (auto &fAbort : Aborts)
			fAbort();
	}

	void CShutdownController::f_EndWaits()
	{
		auto EndWaits = fg_Move(mp_EndWaits);
		for (auto &fEndWait : EndWaits)
			fEndWait();
	}

	TCFuture<void> CShutdownController::f_DestroyLauncher()
	{
		return fg_TempCopy(mp_Launcher).f_Destroy();
	}

	// This flag is set when fp_StopApp begins. Use the distributed app's earlier m_bStoppingApp flag to refuse work that must stop before
	// distribution shutdown preparation can suspend.
	bool CShutdownController::f_IsShuttingDown() const
	{
		return mp_bShuttingDown;
	}

	bool CShutdownController::f_RefusesLaunches() const
	{
		return mp_bRefusesLaunches;
	}

	fp64 CShutdownController::f_GracefulTimeLeft() const
	{
		return fp_TimeLeft(mp_Budget - mp_Budget / 6.0);
	}

	fp64 CShutdownController::f_ForceStopTimeLeft() const
	{
		return fp_TimeLeft(fp_ForceStopDeadline());
	}

	fp64 CShutdownController::fp_ForceStopDeadline() const
	{
		return mp_Budget - mp_Budget / 18.0;
	}

	fp64 CShutdownController::fp_TimeLeft(fp64 _Deadline) const
	{
		return fg_Max(_Deadline - mp_Stopwatch.f_GetTime(), fp64(0.001));
	}

	// f_AbortWork calls the callback at most once in the AppManager actor’s current turn. Destroying the subscription queues removal, so the callback can
	// still run before that removal takes effect.
	CActorSubscription CShutdownController::f_RegisterAbort(NFunction::TCFunctionMovable<void ()> &&_fAbort)
	{
		uint64 iAbort = ++mp_iCallback;
		mp_Aborts[iAbort] = fg_Move(_fAbort);

		return g_ActorSubscription / [this, iAbort]
			{
				mp_Aborts.f_Remove(iAbort);
			}
		;
	}

	NException::CExceptionPointer CShutdownController::fsp_ShuttingDownError()
	{
		return DMibErrorInstance("The AppManager is shutting down").f_ExceptionPointer();
	}

	// Set the in-process launcher's deadline before requesting destruction. The launcher reads it at the start of destruction and can stop
	// waiting before its own host-connection timeout.
	void CShutdownController::f_SetInProcessDestroyDeadline(TCActor<CDistributedAppInProcessActor> const &_Launcher) const
	{
		_Launcher(&CDistributedAppInProcessActor::f_SetDestroyDeadline, mp_Stopwatch, fp_ForceStopDeadline())
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to set the destroy deadline of an in-process application")
		;
	}

	TCActor<CProcessLauncherActor> const &CShutdownController::f_Launcher() const
	{
		return mp_Launcher;
	}
}
