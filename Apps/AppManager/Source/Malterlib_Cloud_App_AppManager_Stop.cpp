// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::fp_AbortPendingDistributedAppWaits(CApplication &_Application, CStr const &_Error)
	{
		auto OnRegister = fg_Move(_Application.m_OnRegisterDistributedApp);
		for (auto &Promise : OnRegister)
			Promise.f_SetException(DMibErrorInstance(_Error));

		auto OnStarted = fg_Move(_Application.m_OnStartedDistributedApp);
		for (auto &Promise : OnStarted)
			Promise.f_SetException(DMibErrorInstance(_Error));

		if (_Application.m_pEnvironmentStartupEnd && !_Application.m_pEnvironmentStartupEnd->f_IsSet())
			_Application.m_pEnvironmentStartupEnd->f_SetException(DMibErrorInstance(_Error));
	}

	TCFuture<uint32> CAppManagerActor::CApplication::f_Stop(EStopFlag _Flags)
	{
		return m_pThis->fp_StopApplication(TCSharedPointer<CApplication>(fg_Explicit(this)), _Flags);
	}

	TCFuture<uint32> CAppManagerActor::fp_StopApplication(TCSharedPointer<CApplication> _pApplication, EStopFlag _Flags)
	{
		if (_pApplication->m_bDeleted)
			co_return 0;

		if (_Flags & EStopFlag_PreventLaunchUser)
			_pApplication->m_bPreventLaunch_User = true;
		if (_Flags & EStopFlag_PreventLaunchUpdate)
			_pApplication->m_bPreventLaunch_Update = true;

		TCFuture<void> SaveStateFuture;

		if (_Flags & (EStopFlag_PreventLaunchUser | EStopFlag_PreventLaunchUpdate))
			SaveStateFuture = fp_UpdateApplicationJson(_pApplication);
		else
			SaveStateFuture = g_Void;

		bool bWasStopped = _pApplication->m_bStopped && !_pApplication->m_bStopIncomplete;
		_pApplication->m_bLaunched = false;
		_pApplication->m_bStopped = true;
		_pApplication->m_bStopIncomplete = true;

		// Skip the recursive wait when the pending stop is closing encryption and therefore also stopping the caller's environment. A shutdown or removal asks
		// for the close itself and waits for it.
		if (_pApplication->m_bPendingStop && _pApplication->m_bClosingEncryption && !(_Flags & EStopFlag_CloseEncryption))
		{
			co_await (fg_Move(SaveStateFuture) % "Failed to save the state of the application");

			co_return 0;
		}

		if (_Flags & EStopFlag_AutoStart)
			_pApplication->m_bAutoStart = true;

		while (_pApplication->m_bPendingStop && !_pApplication->m_bDeleted)
		{
			co_await _pApplication->m_OnStops.f_Insert().f_Future();

			// The close can wait for the environment whose stop is waiting here
			if (_pApplication->m_bPendingStop && _pApplication->m_bClosingEncryption && !(_Flags & EStopFlag_CloseEncryption))
			{
				co_await (fg_Move(SaveStateFuture) % "Failed to save the state of the application");

				co_return 0;
			}
		}

		// A stop resumed after forced removal can refer to an application whose dependents now belong to a replacement. Leave them alone.
		if (_pApplication->m_bDeleted)
		{
			fg_Move(SaveStateFuture) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save the state of application '{}'"_f << _pApplication->m_Name);

			co_return 0;
		}

		_pApplication->m_bPendingStop = true;

		bool bSuccessfulStop = false;
		auto Cleanup = g_OnScopeExit / [&]
			{
				fp_StopApplication_Finish(_pApplication, bSuccessfulStop);
			}
		;

		co_await fp_StopApplication_StopDependents(_pApplication, fg_Move(SaveStateFuture));

		// A guest can survive a host restart with an application the new host has yet to launch. Ask its connected agent to stop that
		// process too, unless it already confirmed a stop.
		if (!_pApplication->m_pLaunchedEnvironment && !_pApplication->m_bDeleted && !_pApplication->m_bStopConfirmed)
		{
			auto *pEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(_pApplication->m_Settings.m_LaunchEnvironment);
			if (pEnvironment && (*pEnvironment)->m_AgentInterface)
				_pApplication->m_pLaunchedEnvironment = *pEnvironment;
		}

		TCAsyncResult<uint32> StopResult;
		if (_pApplication->m_pLaunchedEnvironment)
			StopResult = co_await fp_StopApplication_InEnvironment(_pApplication).f_Wrap();
		else if (_pApplication->m_ProcessLaunch.f_IsOfType<void>() || bWasStopped || _pApplication->m_bDeleted)
			StopResult.f_SetResult(0);
		else
			StopResult = co_await fp_StopApplication_Process(_pApplication).f_Wrap();

		_pApplication->m_bStopIncomplete = !StopResult;

		if (_pApplication->m_LaunchStatusSeverity == CAppManagerInterface::EStatusSeverity_None || _pApplication->m_LaunchStatus == "Stopping")
			fp_AppLaunchStateChanged(_pApplication, "Stopped", CAppManagerInterface::EStatusSeverity_Warning);

		if (_pApplication->m_BackupClient)
		{
			auto BackupDestroyResult = co_await fg_Move(_pApplication->m_BackupClient).f_Destroy().f_Wrap();
			if (!BackupDestroyResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error stopping application backup: {}", BackupDestroyResult.f_GetExceptionStr());
		}

		_pApplication->m_bAutoStart = (_Flags & EStopFlag_AutoStart) != 0;

		if (_Flags & EStopFlag_CloseEncryption)
		{
			if (!StopResult)
				co_return DMibErrorInstance(fg_Format("Error stopping process, cannot close encryption: {}", StopResult.f_GetExceptionStr()));

			if (_pApplication->m_bDeleted || _pApplication->m_bStopClosesEncryption)
			{
				bSuccessfulStop = true;
				co_return 0;
			}

			_pApplication->m_bStopClosesEncryption = true;
			auto CloseEncryptionResult = co_await _pApplication->f_CloseEncryption(*StopResult).f_Wrap();
			_pApplication->m_bStopClosesEncryption = false;

			if (!CloseEncryptionResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error closing encryption: {}", CloseEncryptionResult.f_GetExceptionStr());

			bSuccessfulStop = true;

			co_return fg_Move(CloseEncryptionResult);
		}

		bSuccessfulStop = true;

		co_return fg_Move(StopResult);
	}

	void CAppManagerActor::fp_StopApplication_Finish(TCSharedPointer<CApplication> const &_pApplication, bool _bSuccessful)
	{
		_pApplication->m_bPendingStop = false;
		_pApplication->f_ResolveLaunchStopWaits();
		auto OnStops = fg_Move(_pApplication->m_OnStops);
		for (auto &OnStop : OnStops)
		{
			if (_bSuccessful)
				OnStop.f_SetResult();
			else
				OnStop.f_SetException(DMibErrorInstance("Pending stop failed"));
		}

		// Recheck dependencies after a stop so launches deferred during the stop can proceed. Keep waiting if the stop failed and a
		// launcher or environment can still reach the process.
		bool bProcessReachable = _pApplication->m_pLaunchedEnvironment || !_pApplication->m_ProcessLaunch.f_IsOfType<void>();
		if ((!_bSuccessful || _pApplication->m_bStopIncomplete) && bProcessReachable)
		{
			if (!mp_InitialStartupResult.f_IsSet() && !mp_Shutdown.f_IsShuttingDown())
				fp_UpdateApplicationDependencies();

			return;
		}

		bool bAutoLaunchWaited = fg_Exchange(_pApplication->m_bAutoLaunchWaitsForStop, false);
		bool bAutoStartAfterStop = _pApplication->m_bStopped && _pApplication->m_bAutoStart;
		if ((bAutoLaunchWaited || bAutoStartAfterStop) && !mp_Shutdown.f_IsShuttingDown())
			fp_UpdateApplicationDependencies();
	}

	TCFuture<void> CAppManagerActor::fp_StopApplication_StopDependents(TCSharedPointer<CApplication> _pApplication, TCFuture<void> _SaveState)
	{
		// Classify dependent and child stops as they start. Count the parent as waiting only for guests after the host stops and state save finish.
		TCFutureVector<uint32> HostChildrenCloses;
		TCFutureVector<uint32> GuestChildrenCloses;
		TCVector<CStr> HostChildrenEnvironments;
		TCVector<CStr> GuestChildrenEnvironments;
		for (auto &pDependent : _pApplication->f_GetDependents())
		{
			bool bGuestOnly = mp_pEnvironmentManager->f_StopWaitsOnlyForGuests(*pDependent);
			pDependent->f_Stop(EStopFlag_AutoStart) > (bGuestOnly ? GuestChildrenCloses : HostChildrenCloses);
			(bGuestOnly ? GuestChildrenEnvironments : HostChildrenEnvironments).f_Insert(pDependent->m_Settings.m_LaunchEnvironment);
		}

		for (auto &ChildApp : _pApplication->m_Children)
		{
			bool bGuestOnly = mp_pEnvironmentManager->f_StopWaitsOnlyForGuests(ChildApp);
			ChildApp.f_Stop(EStopFlag_AutoStart) > (bGuestOnly ? GuestChildrenCloses : HostChildrenCloses);
			(bGuestOnly ? GuestChildrenEnvironments : HostChildrenEnvironments).f_Insert(ChildApp.m_Settings.m_LaunchEnvironment);
		}

		bool bChildrenGuestWait = !GuestChildrenCloses.f_IsEmpty();

		fp_AppLaunchStateChanged(_pApplication, "Stopping", CAppManagerInterface::EStatusSeverity_Warning);

		auto [HostChildrenCloseResults, SaveStateResult] = co_await (fg_AllDoneWrapped(HostChildrenCloses) + fg_Move(_SaveState)).f_Wrap();

		if (bChildrenGuestWait)
			++_pApplication->m_nGuestWaits;
		auto EndChildrenGuestWait = g_OnScopeExit / [_pApplication, bChildrenGuestWait]
			{
				if (bChildrenGuestWait)
					--_pApplication->m_nGuestWaits;
			}
		;

		auto GuestChildrenCloseResults = co_await fg_AllDoneWrapped(GuestChildrenCloses);

		EndChildrenGuestWait.f_Clear();
		if (bChildrenGuestWait)
			--_pApplication->m_nGuestWaits;

		// The caller can continue with other work after an error, so report it only when every dependent has stopped
		if (!HostChildrenCloseResults || !SaveStateResult)
		{
			CStr Error = !HostChildrenCloseResults ? HostChildrenCloseResults.f_GetExceptionStr() : SaveStateResult.f_GetExceptionStr();
			co_return DMibErrorInstance("Failed to stop child application: {}"_f << Error);
		}

		// A force-stop marks the environment before terminating the guest. Log dependent and child stop errors from marked environments
		// and continue stopping this application.
		auto fForceStopped = [&](CStr const &_Environment)
			{
				auto *pEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(_Environment);
				return pEnvironment && (*pEnvironment)->m_bForceStopped;
			}
		;

		CStr ChildCloseErrors;
		auto fAddChildCloseErrors = [&](auto const &_CloseResults, TCVector<CStr> const &_Environments)
			{
				for (umint iChild = 0; iChild < _CloseResults.f_GetLen(); ++iChild)
				{
					auto &CloseResult = _CloseResults[iChild];
					if (CloseResult)
						continue;

					if (fForceStopped(_Environments[iChild]))
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Warning
								, "Stopping application '{}' after an application in the force-stopped environment '{}' failed to stop: {}"
								, _pApplication->m_Name
								, _Environments[iChild]
								, CloseResult.f_GetExceptionStr()
							)
						;
						continue;
					}

					fg_AddStrSep(ChildCloseErrors, CloseResult.f_GetExceptionStr(), "\n");
				}
			}
		;

		fAddChildCloseErrors(*HostChildrenCloseResults, HostChildrenEnvironments);
		fAddChildCloseErrors(GuestChildrenCloseResults, GuestChildrenEnvironments);

		if (!ChildCloseErrors.f_IsEmpty())
			co_return DMibErrorInstance(fg_Format("Errors stopping child applications: {}", ChildCloseErrors));

		co_return {};
	}

	// A successful pre-stop hook lets the backup client stop before the process does. The outer stop cleans up any remaining client.
	TCFuture<void> CAppManagerActor::fp_PreStopApplication(TCSharedPointer<CApplication> _pApplication)
	{
		if (!_pApplication->m_AppInterface || _pApplication->m_AppInterface->f_InterfaceVersion() < CDistributedAppInterfaceClient::EProtocolVersion_SupportPreStop)
			co_return {};

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Pre-stopping application '{}'", _pApplication->m_Name);

		auto fPreStop = [&]
			{
				return _pApplication->m_AppInterface.f_CallActor(&CDistributedAppInterfaceClient::f_PreStop)().f_Timeout(60.0 * 60.0, "Timed out waiting for application pre stop (1 hour)");
			}
		;

		TCAsyncResult<void> PreStopResult;
		if (_pApplication->m_pStoppingEnvironment)
			PreStopResult = co_await _pApplication->m_pStoppingEnvironment->f_EndWithAgent<void>(fPreStop).f_Wrap();
		else
			PreStopResult = co_await fPreStop().f_Wrap();

		if (!PreStopResult)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error pre-stopping application: {}", PreStopResult.f_GetExceptionStr());
		else if (_pApplication->m_BackupClient)
		{
			auto DestroyBackupResult = co_await fg_Move(_pApplication->m_BackupClient).f_Destroy().f_Wrap();
			if (!DestroyBackupResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error stopping application backup: {}", DestroyBackupResult.f_GetExceptionStr());
		}

		co_return {};
	}

	TCFuture<uint32> CAppManagerActor::fp_StopApplication_InEnvironment(TCSharedPointer<CApplication> _pApplication)
	{
		auto pEnvironment = _pApplication->m_pLaunchedEnvironment;
		_pApplication->f_ClearEnvironmentLaunch();

		// Clear the launch flag again because an agent reply may have set it while the stop was waiting.
		_pApplication->m_bLaunched = false;

		_pApplication->m_pStoppingEnvironment = pEnvironment;
		auto FinishEnvironmentStop = g_OnScopeExit / [_pApplication]
			{
				_pApplication->m_pStoppingEnvironment = nullptr;
				auto OnFinished = fg_Move(_pApplication->m_OnEnvironmentStopFinished);
				for (auto &Promise : OnFinished)
					Promise.f_SetResult();
			}
		;

		// Fail the local promises. An outstanding startup-result RPC has a separate wait.
		fp_AbortPendingDistributedAppWaits(*_pApplication, "Application was stopped");

		if (!pEnvironment->m_AgentInterface || _pApplication->m_bDeleted)
			co_return 0;

		bool bGuestWait = pEnvironment->m_Settings.f_Traits().m_bRunsInGuest;
		if (bGuestWait)
			++_pApplication->m_nGuestWaits;
		auto EndGuestWait = g_OnScopeExit / [_pApplication, bGuestWait]
			{
				if (bGuestWait)
					--_pApplication->m_nGuestWaits;
			}
		;

		co_await fp_PreStopApplication(_pApplication);

		// Recheck the application after the pre-stop hook so a stop for a removed application cannot reach a replacement under the same
		// name.
		auto *pCurrentApplication = mp_Applications.f_FindEqual(_pApplication->m_Name);
		bool bReplaced = pCurrentApplication && *pCurrentApplication != _pApplication && (*pCurrentApplication)->m_pLaunchedEnvironment == pEnvironment;

		if (bReplaced)
			co_return 0;

		if (!pEnvironment->m_AgentInterface)
			co_return DMibErrorInstance("The agent of environment '{}' disconnected during the stop"_f << pEnvironment->m_Name);

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Stopping application '{}' in environment '{}'", _pApplication->m_Name, pEnvironment->m_Name);
		auto StopResult = co_await pEnvironment->f_EndWithAgent<uint32>
			(
				[&]
				{
					return pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
						(_pApplication->m_Name)
						.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
					;
				}
			)
			.f_Wrap()
		;

		// Retain the environment association when the stop fails so a retry can reach the process through its agent.
		if (!StopResult && pEnvironment->m_AgentInterface && !_pApplication->m_pLaunchedEnvironment && !_pApplication->m_bDeleted)
			_pApplication->m_pLaunchedEnvironment = pEnvironment;

		if (!StopResult)
		{
			CStr Error = fg_AppManager_SanitizeGuestError(StopResult.f_GetExceptionStr(), 16 * 1024);
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error stopping application '{}' in environment '{}': {}", _pApplication->m_Name, pEnvironment->m_Name, Error);

			co_return DMibErrorInstance(Error);
		}

		_pApplication->m_bStopConfirmed = true;
		fp_DiscardPreviousAppInterface(*_pApplication);

		co_return fg_Move(StopResult);
	}

	TCFuture<uint32> CAppManagerActor::fp_StopApplication_Process(TCSharedPointer<CApplication> _pApplication)
	{
		co_await fp_PreStopApplication(_pApplication);

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Stopping process '{}'", _pApplication->m_Name);

		TCAsyncResult<uint32> StopResult;
		if (_pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInterfaceLaunchActor>>())
			StopResult = co_await _pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>()(&CProcessLaunchActor::f_StopProcess).f_Wrap();
		else if (_pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInProcessActor>>())
		{
			// Treat an expired teardown deadline as a failed stop so an update cannot replace files an in-process application may still
			// use.
			auto InProcessLaunch = _pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>();
			auto StopAppResult = co_await InProcessLaunch(&CDistributedAppInProcessActor::f_StopApp).f_Wrap();
			auto Result = co_await fg_Move(InProcessLaunch).f_Destroy().f_Wrap();
			if (!Result)
				StopResult.f_SetException(fg_Move(Result));
			else if (!StopAppResult)
			{
				StopResult.f_SetException(fg_Move(StopAppResult));
				_pApplication->f_Clear();
			}
			else
				StopResult.f_SetResult(0);
		}
		else
			StopResult.f_SetException(DMibErrorInstance("Application no longer running, cannot stop"));

		if (!StopResult)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error stopping application: {}", StopResult.f_GetExceptionStr());
		else
		{
			if (*StopResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Application '{}' exited with non 0 status: {}", _pApplication->m_Name, *StopResult);
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Application '{}' exited cleanly", _pApplication->m_Name);
			_pApplication->f_Clear();
		}

		co_return fg_Move(StopResult);
	}
}
