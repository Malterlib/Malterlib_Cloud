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

		// An automatic stop that ends early, as when a dependent fails to stop, keeps the launch for when the process has
		// ended.
		if (_Flags & EStopFlag_AutoStart)
			_pApplication->m_bAutoStart = true;

		while (_pApplication->m_bPendingStop && !_pApplication->m_bDeleted)
			co_await _pApplication->m_OnStops.f_Insert().f_Future();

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

		TCAsyncResult<uint32> StopResult;
		if (_pApplication->m_ProcessLaunch.f_IsOfType<void>() || bWasStopped || _pApplication->m_bDeleted)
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
		auto OnStops = fg_Move(_pApplication->m_OnStops);
		for (auto &OnStop : OnStops)
		{
			if (_bSuccessful)
				OnStop.f_SetResult();
			else
				OnStop.f_SetException(DMibErrorInstance("Pending stop failed"));
		}

		// A dependency pass during the stop skips an application that is stopped without automatic start, which the end of an
		// automatic stop changes, so a pass that the dependency it waits for made can have skipped it. A stop that failed can
		// leave the process running, so the launch keeps waiting for a stop that completes, unless no launcher can reach the
		// process any more, as when the stop of an in-process application failed: no stop would complete then, and
		// fp_AutoStartApp launches the application. That includes a stop that failed before it reached the process, as when a
		// dependent failed to stop, of an application without a process to stop.
		bool bProcessReachable = !_pApplication->m_ProcessLaunch.f_IsOfType<void>();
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
		TCFutureVector<uint32> ChildrenCloses;

		// Stop all children and dependents first
		for (auto &pDependent : _pApplication->f_GetDependents())
			pDependent->f_Stop(EStopFlag_AutoStart) > ChildrenCloses;

		for (auto &ChildApp : _pApplication->m_Children)
			ChildApp.f_Stop(EStopFlag_AutoStart) > ChildrenCloses;

		fp_AppLaunchStateChanged(_pApplication, "Stopping", CAppManagerInterface::EStatusSeverity_Warning);

		auto [ChildrenCloseResults, SaveStateResult] = co_await ((fg_AllDoneWrapped(ChildrenCloses) + fg_Move(_SaveState)) % "Failed to stop child application");

		CStr ChildCloseErrors;
		for (auto &ChildCloseResult : ChildrenCloseResults)
		{
			if (!ChildCloseResult)
				fg_AddStrSep(ChildCloseErrors, ChildCloseResult.f_GetExceptionStr(), "\n");
		}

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

		auto PreStopResult = co_await _pApplication->m_AppInterface.f_CallActor(&CDistributedAppInterfaceClient::f_PreStop)()
			.f_Timeout(60.0 * 60.0, "Timed out waiting for application pre stop (1 hour)")
			.f_Wrap()
		;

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
