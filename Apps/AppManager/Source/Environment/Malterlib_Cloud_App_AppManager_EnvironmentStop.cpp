// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Ends one count of m_nAutoStartDelays after the relaunch delay and lets automatic starts try again
	void CAppManagerActor::CEnvironmentManager::fp_EndAutoStartDelayLater(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		fg_OneshotTimer
			(
				mp_pThis->mp_RelaunchDelay
				, [this, pEnvironment = _pEnvironment]() -> TCFuture<void>
				{
					--pEnvironment->m_nAutoStartDelays;
					if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
						mp_pThis->fp_UpdateApplicationDependencies();

					co_return {};
				}
			)
		;
	}

	// Start teardown in the background. Recheck dependencies after cleanup because a relaunch delay may have expired while stopping.
	void CAppManagerActor::CEnvironmentManager::fp_StopEnvironmentAfterFailedStart(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Failure)
	{
		++_pEnvironment->m_nAutoStartDelays;
		_pEnvironment->m_bLastStartFailed = true;
		fp_StopEnvironmentInternal(_pEnvironment) > [this, _pEnvironment, _Failure](TCAsyncResult<void> &&_Result)
			{
				if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to stop environment '{}' after {}: {}", _pEnvironment->m_Name, _Failure, _Result.f_GetExceptionStr());

				fp_EndAutoStartDelayLater(_pEnvironment);

				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;
	}

	// Stop without waiting for all application operations. Give package maintenance time to finish within the applicable budget so
	// interruption does not leave broken packages.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_StopEnvironmentAfterAgentUpdates(TCSharedPointer<CEnvironment> _pEnvironment, fp64 _GuestDeferralsEnd)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		auto GuestWorkClosed = _pEnvironment->f_CloseGuestWork();

		// During an ordinary close, wait for admitted package work and in-flight file-apply calls. During orderly shutdown, skip this wait.
		while ((_pEnvironment->f_AgentUpdateDefersStop(_GuestDeferralsEnd) || _pEnvironment->m_nFileApplies) && !_pEnvironment->m_bDeleted && !mp_pThis->mp_Shutdown.f_IsShuttingDown())
			co_await fg_Timeout(1.0);

		// An environment that was added again has the same names, so the stop would reach its instance
		if (_pEnvironment->m_bDeleted)
			co_return {};

		co_await fp_StopEnvironmentInternal(_pEnvironment);

		co_return {};
	}

	// Callers that need idle applications or finished agent updates must drain them and close update admission before calling this stop.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StopEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		// Ask startup to abort and wait for it before stopping the instance. Otherwise it could launch after teardown.
		if (_pEnvironment->m_bStarting && !_pEnvironment->m_bStopping && !_pEnvironment->m_bStartAbortRequested)
		{
			_pEnvironment->f_AbortStart();
			_pEnvironment->f_EndAgentWaits();
		}

		// Keep new starts waiting for this stop when the pending start finishes and the stop resumes.
		{
			auto StopWait = _pEnvironment->f_HoldForStopWait();

			while (_pEnvironment->m_bStarting && !_pEnvironment->m_bStopping)
			{
				auto StartResult = co_await _pEnvironment->m_OnAgentConnected.f_Insert().f_Future().f_Wrap();
				if (!StartResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment '{}' start before stop failed: {}", _pEnvironment->m_Name, StartResult.f_GetExceptionStr());
			}
		}

		if (_pEnvironment->m_bStopping)
		{
			co_await _pEnvironment->m_OnStopFinished.f_Insert().f_Future();
			co_return {};
		}

		_pEnvironment->m_bStopping = true;

		// Release the admission closure of a waiting guest restart that this stop supersedes.
		for (auto *pClosure : _pEnvironment->m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithStop)
				pClosure->f_End();
		}

		CStr StopError;
		auto Cleanup = g_OnScopeExit / [_pEnvironment, &StopError]
			{
				_pEnvironment->m_bStopping = false;

				auto OnStopFinished = fg_Move(_pEnvironment->m_OnStopFinished);
				for (auto &Promise : OnStopFinished)
				{
					if (StopError.f_IsEmpty())
						Promise.f_SetResult();
					else
						Promise.f_SetException(DMibErrorInstance(StopError));
				}
			}
		;

		// Keep the agent connected while current and pending application stops can still use it. Bound guest calls by their own stop
		// deadlines.
		{
			TCFutureVector<uint32> ApplicationStops;
			TCFutureVector<void> StartedStops;
			for (auto &pApplication : mp_pThis->mp_Applications)
			{
				if (pApplication->m_pLaunchedEnvironment == _pEnvironment)
					pApplication->f_Stop(EStopFlag_AutoStart) > ApplicationStops;
				else if (pApplication->m_pStoppingEnvironment == _pEnvironment)
					pApplication->m_OnEnvironmentStopFinished.f_Insert().f_Future() > StartedStops;
			}

			auto [StopResults, StartedStopResults] = co_await (fg_AllDoneWrapped(ApplicationStops) + fg_AllDoneWrapped(StartedStops));
			for (auto &StopResult : StopResults)
			{
				if (!StopResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to stop application in environment '{}': {}", _pEnvironment->m_Name, StopResult.f_GetExceptionStr());
			}
		}

		_pEnvironment->m_bStarted = false;
		++_pEnvironment->m_nStops;

		// Ask the connected agent to shut down the guest before using a host stop, which can display a confirmation dialog in a logged-in
		// VM.
		bool bGuestShutdown = false;
		bool bWindowGuestShutdownFailed = false;
		if (_pEnvironment->m_Settings.f_Traits().m_bAgentShutsDownMachine && _pEnvironment->m_AgentInterface)
		{
			// A VM owned by the window client has no host-side machine actor. Request shutdown through its guest agent.
			bool bWindowHostedVM = _pEnvironment->m_bWindowOpen && !_pEnvironment->m_Actor;

			auto ShutdownResult = co_await _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ShutdownEnvironment)()
				.f_Timeout(30.0, "Timed out requesting the environment shutdown")
				.f_Wrap()
			;

			if (ShutdownResult)
				bGuestShutdown = true;
			else
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to shut down environment '{}' from inside: {}", _pEnvironment->m_Name, ShutdownResult.f_GetExceptionStr());
				bWindowGuestShutdownFailed = bWindowHostedVM;
			}
		}

		f_OnEnvironmentAgentLost(_pEnvironment, "Environment '{}' stopped"_f << _pEnvironment->m_Name);

		{
			TCFutureVector<void> InterfaceDestroys;

			if (_pEnvironment->m_AgentInterface)
			{
				_pEnvironment->m_AgentInterface.f_Destroy() > InterfaceDestroys;
				_pEnvironment->m_AgentInterface.f_Clear();
			}

			if (_pEnvironment->m_AgentAppInterface)
			{
				_pEnvironment->m_AgentAppInterface.f_Destroy() > InterfaceDestroys;
				_pEnvironment->m_AgentAppInterface.f_Clear();
			}

			// A guest that already shut down doesn't answer
			co_await fg_AllDone(InterfaceDestroys).f_Timeout(10.0, "Timed out waiting for the agent to release its interfaces").f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment agent interfaces")
			;
		}

		_pEnvironment->m_AgentHostID = {};
		++_pEnvironment->m_AgentInterfaceAssignSequence; // The end of this registration can arrive after the stop

		_pEnvironment->f_SetAgentUpdateInProgress({});

		// A missing local machine actor can mean a client session or a surviving window host owns the VM. Leave teardown of the
		// client-owned VM to its session.
		co_await fp_StopEnvironmentInstance(_pEnvironment, bGuestShutdown);

		// Keep the stopped container so its writable layer survives a later reuse.
		{
			auto StopResult = co_await fp_StopEnvironmentContainer(_pEnvironment).f_Wrap();
			if (!StopResult)
			{
				StopError = StopResult.f_GetExceptionStr();
				_pEnvironment->f_SetStatus(StopError, CAppManagerInterface::EStatusSeverity_Error);
				co_return StopResult.f_GetException();
			}
		}

		if (bWindowGuestShutdownFailed && _pEnvironment->m_bWindowOpen)
		{
			StopError = "The virtual machine of environment '{}' runs in a window and did not shut down. Close the window to stop it."_f << _pEnvironment->m_Name;
			_pEnvironment->f_SetStatus(StopError, CAppManagerInterface::EStatusSeverity_Error);
			co_return DMibErrorInstance(StopError);
		}

		fp_ClearStoppedEnvironmentApplications(_pEnvironment);

		// Preserve the earlier error when teardown follows a failed start or agent exit.
		if (_pEnvironment->m_StatusSeverity != CAppManagerInterface::EStatusSeverity_Error)
			_pEnvironment->f_SetStatus("Stopped", CAppManagerInterface::EStatusSeverity_Warning);

		co_return {};
	}

	// Treat stopped guests as unable to run their old processes even if an individual application stop failed
	void CAppManagerActor::CEnvironmentManager::fp_ClearStoppedEnvironmentApplications(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
				continue;

			pApplication->f_Clear();
			mp_pThis->fp_DiscardPreviousAppInterface(*pApplication);
			pApplication->m_bStopIncomplete = false;
			mp_pThis->fp_AbortPendingDistributedAppWaits(*pApplication, "Environment '{}' stopped"_f << _pEnvironment->m_Name);
		}
	}

	// Ends the waits for replies of the agent and fails the launches in the environment
	void CAppManagerActor::CEnvironmentManager::f_OnEnvironmentAgentLost(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Error)
	{
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment != _pEnvironment->m_Name)
				continue;

			pApplication->m_bEnvironmentLaunchFailed = true;
			mp_pThis->fp_AbortPendingDistributedAppWaits(*pApplication, _Error);
		}

		_pEnvironment->f_EndAgentCalls(_Error);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_ForceStopGuestEnvironment(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_bForceStopped)
			co_return {};

		_pEnvironment->m_bForceStopped = true;

		_pEnvironment->m_bForceStopping = true;
		auto ForceStopFinished = g_OnScopeExit / [_pEnvironment]
			{
				_pEnvironment->m_bForceStopping = false;

				auto OnForceStopFinished = fg_Move(_pEnvironment->m_OnForceStopFinished);
				for (auto &Promise : OnForceStopFinished)
					Promise.f_SetResult();
			}
		;

		CStr Error = "Environment '{}' was force-stopped by the AppManager shutdown"_f << _pEnvironment->m_Name;

		if (_pEnvironment->m_bStarting)
			_pEnvironment->f_AbortStart();

		auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
		for (auto &Promise : OnAgentConnected)
			Promise.f_SetException(DMibErrorInstance(Error));

		auto OnAgentConfigured = fg_Move(_pEnvironment->m_OnAgentConfigured);
		for (auto &Promise : OnAgentConfigured)
			Promise.f_SetException(DMibErrorInstance(Error));

		f_OnEnvironmentAgentLost(_pEnvironment, Error);

		TCSet<CStr> HostIDs;
		if (!_pEnvironment->m_AgentHostID.f_IsEmpty())
			HostIDs[_pEnvironment->m_AgentHostID];

		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			bool bInEnvironment
				= pApplication->m_Settings.m_LaunchEnvironment == _pEnvironment->m_Name
				|| pApplication->m_pLaunchedEnvironment == _pEnvironment
				|| pApplication->m_pStoppingEnvironment == _pEnvironment
			;

			if (!bInEnvironment)
				continue;

			mp_pThis->fp_AbortPendingDistributedAppWaits(*pApplication, Error);

			if (!pApplication->m_AssociatedHostID.f_IsEmpty())
				HostIDs[pApplication->m_AssociatedHostID];
		}

		_pEnvironment->m_bStarted = false;

		// Start runtime shutdown while the connection closes. A guest that cannot respond can delay the connection teardown.
		TCFutureVector<void> Disconnects;

		if (_pEnvironment->m_AgentInterface)
		{
			_pEnvironment->m_AgentInterface.f_Destroy() > Disconnects;
			_pEnvironment->m_AgentInterface.f_Clear();
		}

		if (_pEnvironment->m_AgentAppInterface)
		{
			_pEnvironment->m_AgentAppInterface.f_Destroy() > Disconnects;
			_pEnvironment->m_AgentAppInterface.f_Clear();
		}

		for (auto &HostID : HostIDs)
			mp_pThis->mp_State.m_DistributionManager(&CActorDistributionManager::f_KickHost, HostID) > Disconnects;

		// A container that survives termination can still hold encrypted storage open when the application tries to close it.
		co_await fp_KillEnvironmentContainer(_pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to kill environment container");

		if (_pEnvironment->m_Actor)
		{
			co_await fg_TempCopy(_pEnvironment->m_Actor)(&CEnvironmentActor::f_ForceStop).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to force-stop the instance of an environment")
			;
		}

		co_await fg_AllDone(Disconnects).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to disconnect the guest of an environment");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StopEnvironmentAtShutdown(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto StopResult = co_await fp_StopEnvironmentInternal(_pEnvironment)
			.f_Timeout(mp_pThis->mp_Shutdown.f_GracefulTimeLeft(), "Timed out stopping the environment gracefully at shutdown")
			.f_Wrap()
		;

		if (!StopResult)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Force-stopping environment '{}' at shutdown: {}", _pEnvironment->m_Name, StopResult.f_GetExceptionStr());

			co_await fp_ForceStopGuestEnvironment(_pEnvironment).f_Timeout(mp_pThis->mp_Shutdown.f_ForceStopTimeLeft(), "Timed out force-stopping the environment at shutdown").f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to force-stop environment at shutdown")
			;
		}

		// Give a force-stop already in progress time to finish using the runtime. Shutdown ends short commands after the environment stop pass.
		if (_pEnvironment->m_bForceStopping)
		{
			co_await _pEnvironment->m_OnForceStopFinished.f_Insert()
				.f_Future()
				.f_Timeout(mp_pThis->mp_Shutdown.f_ForceStopTimeLeft(), "Timed out waiting for the force-stop of the environment")
				.f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to wait for the force-stop of an environment at shutdown")
			;
		}

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::f_ForceStopEnvironments(TCFutureVector<void> &o_ForceStops)
	{
		for (auto &pEnvironment : m_Environments)
		{
			// A container that survived AppManager can reconnect without a corresponding instance actor. Include it in force-stop.
			bool bContainerRuns
				= pEnvironment->m_Settings.f_Traits().m_bHasContainer
				&& (pEnvironment->m_AgentInterface || pEnvironment->m_bStarted || pEnvironment->m_bStarting || pEnvironment->m_bStopping)
			;

			if (pEnvironment->m_bForceStopping)
				pEnvironment->m_OnForceStopFinished.f_Insert().f_Future() > o_ForceStops;
			else if (pEnvironment->m_Actor || bContainerRuns)
				fp_ForceStopGuestEnvironment(pEnvironment) > o_ForceStops;
		}
	}

	void CAppManagerActor::CEnvironmentManager::f_EndColimaWaitsAtShutdown()
	{
		if (mp_ColimaSystem)
			mp_ColimaSystem(&CColimaSystemActor::f_BeginShutdown) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the colima waits at shutdown");
	}

	void CAppManagerActor::CEnvironmentManager::f_CloseGuestWorkAtShutdown()
	{
		for (auto &pEnvironment : m_Environments)
		{
			++pEnvironment->m_nGuestWorkClosed;

			pEnvironment->f_ResolveHostStagingWaits();

			// Abort startup early because the environment's stop can begin later in AppManager shutdown.
			if (pEnvironment->m_bStarting)
				pEnvironment->f_AbortInstanceStart();
		}
	}

	void CAppManagerActor::CEnvironmentManager::f_AbortStarts()
	{
		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_bStarting)
				pEnvironment->f_AbortStart();
		}
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_DestroyInstances()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		TCFutureVector<void> Destroys;

		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_Actor)
				fg_Move(pEnvironment->m_Actor).f_Destroy() > Destroys;
		}

		co_await fg_AllDone(Destroys).f_Timeout(mp_pThis->mp_Shutdown.f_ForceStopTimeLeft(), "Timed out destroying the instances of environments").f_Wrap()
			> LogError.f_Warning("Failed to destroy the instances of environments")
		;

		// Retain the actor references so an operation that resumes after destruction gets an actor error instead of trying to use an empty
		// handle.
		if (mp_ColimaSystem)
		{
			co_await fg_TempCopy(mp_ColimaSystem).f_Destroy().f_Timeout(mp_pThis->mp_Shutdown.f_ForceStopTimeLeft(), "Timed out destroying the colima system").f_Wrap()
				> LogError.f_Warning("Failed to destroy the colima system")
			;
		}

#ifdef DPlatformFamily_macOS
		if (mp_AppleContainerSystem)
		{
			co_await fg_TempCopy(mp_AppleContainerSystem).f_Destroy().f_Timeout(mp_pThis->mp_Shutdown.f_ForceStopTimeLeft(), "Timed out destroying the Apple container system").f_Wrap()
				> LogError.f_Warning("Failed to destroy the Apple container system")
			;
		}
#endif

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_StopEnvironmentsAtShutdown()
	{
		TCFutureVector<void> EnvironmentStops;
		for (auto &pEnvironment : m_Environments)
			fp_StopEnvironmentAtShutdown(pEnvironment) > EnvironmentStops;

		co_await fg_AllDoneWrapped(EnvironmentStops);

		co_return {};
	}
}
