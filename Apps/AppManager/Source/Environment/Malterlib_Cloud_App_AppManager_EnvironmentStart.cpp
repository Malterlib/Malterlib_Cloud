// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Stop leftover host processes before launching new agents from the same directories.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_KillStaleAgents()
	{
		TCVector<CStr> EnvironmentDirectories;
		EnvironmentDirectories.f_Insert(mp_pThis->mp_State.m_RootDirectory / mcp_pEnvironmentStorageDirectory);
		for (auto &pEnvironment : m_Environments)
		{
			if (!pEnvironment->m_Settings.m_ParentApplication.f_IsEmpty())
				EnvironmentDirectories.f_Insert(f_GetEnvironmentStorageDirectory(*pEnvironment));
		}

		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				g_Dispatch(BlockingActorCheckout) / [EnvironmentDirectories = fg_Move(EnvironmentDirectories)]()
				{
					for (auto &EnvironmentDirectory : EnvironmentDirectories)
					{
						if (CFile::fs_FileExists(EnvironmentDirectory, EFileAttrib_Directory))
							CProcessLaunch::fs_KillProcessesInDirectory("*", {}, EnvironmentDirectory, 10.0);
					}
				}
			)
			.f_Wrap()
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to kill stale environment agents")
		;

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::f_AutoStartEnvironmentsAtStartup()
	{
		for (auto &pEnvironment : m_Environments)
		{
			// The status sensor still shows the status from before the restart
			pEnvironment->f_SetStatus(fg_TempCopy(pEnvironment->m_Status), pEnvironment->m_StatusSeverity);

			if
			(
				pEnvironment->m_Settings.m_bAutoStart
				&& !pEnvironment->m_bStoppedManually
				&& !pEnvironment->m_nAutoStartDelays
				&& !pEnvironment->m_bRemoving
				&& !pEnvironment->m_bDataRemovalStarted
			)
			{
				f_EnsureEnvironmentStarted(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to auto-start environment");
			}
		}
	}

	void CAppManagerActor::CEnvironmentManager::f_AutoStartEnvironments()
	{
		if (mp_pThis->mp_pEnvironmentAgent || mp_pThis->mp_State.m_bStoppingApp)
			return;

		for (auto &pEnvironment : m_Environments)
		{
			auto &Environment = *pEnvironment;
			if (!Environment.m_Settings.m_bAutoStart || Environment.m_bStoppedManually)
				continue;

			if
			(
				Environment.f_IsStarted()
				|| Environment.m_bStarting
				|| Environment.m_bStopping
				|| Environment.m_bRemoving
				|| Environment.m_bDataRemovalStarted
				|| Environment.m_nRestartsPending
				|| Environment.m_bWindowOpen
				|| Environment.m_nAutoStartDelays
				|| f_EnvironmentWaitsForSettingsRestart(pEnvironment)
			)
			{
				continue;
			}

			CStr Error;
			CAppManagerInterface::EStatusSeverity Severity;
			if (!f_EnvironmentStorageReady(Environment, Error, Severity) || !f_EnvironmentMountsReady(Environment, Error, Severity))
			{
				if (Environment.m_Status != Error)
					Environment.f_SetStatus(Error, Severity);
				continue;
			}

			f_EnsureEnvironmentStarted(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to auto-start environment");
		}
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_EnsureEnvironmentStarted(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		// A registered agent does not settle a start until the start rechecks the connection. Wait for that result when joining.
		if (_pEnvironment->m_bStarting)
		{
			if (_pEnvironment->m_bStartAbortRequested)
				co_return DMibErrorInstance("The start of environment '{}' is being aborted"_f << _pEnvironment->m_Name);

			co_await _pEnvironment->m_OnStartFinished.f_Insert().f_Future();
			co_return {};
		}

		if (_pEnvironment->f_IsStarted() && !_pEnvironment->m_bStopping && !_pEnvironment->m_nStopsWaitingForStart)
			co_return {};

		co_return co_await fp_StartEnvironmentInternal(_pEnvironment, _Start);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StartEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		for (;;)
		{
			if (_pEnvironment->m_bDeleted)
				co_return DMibErrorInstance("Environment has been deleted");

			if (_pEnvironment->m_bRemoving)
				co_return DMibErrorInstance("Environment is being removed");

			if (_pEnvironment->m_bDataRemovalStarted)
				co_return DMibErrorInstance("A removal of the environment deleted part of its data. Remove it again with --delete-application-data.");

			if (_pEnvironment->m_bReplacingContainerAfterPull)
				co_return DMibErrorInstance("Environment is being pulled");

			if (mp_pThis->mp_State.m_bStoppingApp)
				co_return DMibErrorInstance("The AppManager is stopping");

			if (_pEnvironment->m_bStarting)
			{
				if (_pEnvironment->m_bStartAbortRequested)
					co_return DMibErrorInstance("The start of environment '{}' is being aborted"_f << _pEnvironment->m_Name);

				co_await _pEnvironment->m_OnStartFinished.f_Insert().f_Future();
				co_return {};
			}

			// Let the pending stop proceed after it finishes waiting for startup. A new start can try again after that stop completes.
			bool bStopping = _pEnvironment->m_bStopping || _pEnvironment->m_nStopsWaitingForStart;
			if (_pEnvironment->f_IsStarted() && !bStopping)
				co_return {};

			if (!bStopping)
				break;

			// Let the previous stop release shared resources such as the bundle lock before launching another instance.
			auto StopResult = co_await _pEnvironment->m_OnStopFinished.f_Insert().f_Future().f_Wrap();
			if (!StopResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment '{}' stop before start failed: {}", _pEnvironment->m_Name, StopResult.f_GetExceptionStr());
		}

		if (_Start == EEnvironmentStart::mc_UnlessStoppedManually && _pEnvironment->m_bStoppedManually)
			co_return DMibErrorInstance("Environment '{}' was stopped. Start it with --environment-start."_f << _pEnvironment->m_Name);

		// The removal of storage can have given up while the start waited for a stop
		if (_Start == EEnvironmentStart::mc_EvenIfStoppedManually && _pEnvironment->m_bStoppedManually && !_pEnvironment->m_nStorageRemovals)
			co_return DMibErrorInstance("Environment '{}' is not needed any more"_f << _pEnvironment->m_Name);

		if (_pEnvironment->m_bWindowOpen)
			co_return DMibErrorInstance("Environment '{}' is open in a window"_f << _pEnvironment->m_Name);

		{
			CStr Error;
			CAppManagerInterface::EStatusSeverity Severity;
			if (!f_EnvironmentStorageReady(*_pEnvironment, Error, Severity) || !f_EnvironmentMountsReady(*_pEnvironment, Error, Severity))
			{
				_pEnvironment->f_SetStatus(Error, Severity);
				co_return DMibErrorInstance("Cannot start environment '{}': {}"_f << _pEnvironment->m_Name << Error);
			}
		}

		_pEnvironment->m_bStarting = true;
		_pEnvironment->m_bStopping = false;

		// Keep the shared runtime use until cleanup clears the starting flag so a Colima restart can include this environment in its stop pass.
		TCSharedPointer<CActorSubscription> pContainerSystemUse = fg_Construct();

		bool bConnected = false;
		CExceptionPointer pStartError; // Stays empty when the start ends without a result, as when the AppManager is destroyed.
		auto Cleanup = g_OnScopeExit / [&, _pEnvironment]
			{
				_pEnvironment->m_bStarting = false;
				_pEnvironment->m_bStartAbortRequested = false;
				_pEnvironment->m_bInstanceStartAborted = false;
				auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
				for (auto &Promise : _pEnvironment->m_OnStartFinished)
					OnAgentConnected.f_Insert(fg_Move(Promise));
				_pEnvironment->m_OnStartFinished.f_Clear();

				for (auto &Promise : OnAgentConnected)
				{
					if (bConnected)
						Promise.f_SetResult();
					else if (pStartError)
						Promise.f_SetException(pStartError);
					else
						Promise.f_SetException(DMibErrorInstance("Environment '{}' failed to start"_f << _pEnvironment->m_Name));
				}
			}
		;

		auto StartResult = co_await fp_StartEnvironmentInstance(_pEnvironment, pContainerSystemUse).f_Wrap();
		if (!StartResult)
		{
			pStartError = StartResult.f_GetException();
			co_return StartResult.f_GetException();
		}

		if (auto pException = fp_CheckEnvironmentStartStillConnected(_pEnvironment))
		{
			pStartError = pException;
			co_return pException;
		}

		bConnected = true;

		co_return {};
	}

	CExceptionPointer CAppManagerActor::CEnvironmentManager::fp_CheckEnvironmentStartAborted(CEnvironment const &_Environment)
	{
		if (_Environment.m_bDeleted)
			return DMibErrorInstance("Environment has been deleted").f_ExceptionPointer();

		if (_Environment.m_bRemoving || _Environment.m_bStartAbortRequested || mp_pThis->mp_Shutdown.f_IsShuttingDown())
			return DMibErrorInstance("The start of environment '{}' was aborted"_f << _Environment.m_Name).f_ExceptionPointer();

		return nullptr;
	}

	// If the agent disconnects after registration but before this check, fail startup and let its failure handling stop the instance and
	// arrange a retry.
	CExceptionPointer CAppManagerActor::CEnvironmentManager::fp_CheckEnvironmentStartStillConnected(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		if (_pEnvironment->m_bDeleted || _pEnvironment->m_bRemoving || _pEnvironment->m_bStartAbortRequested || _pEnvironment->m_bStopping || mp_pThis->mp_Shutdown.f_IsShuttingDown())
			return DMibErrorInstance("The start of environment '{}' was aborted"_f << _pEnvironment->m_Name).f_ExceptionPointer();

		if (_pEnvironment->f_IsStarted())
			return nullptr;

		_pEnvironment->f_SetStatus("Agent disconnected during startup", CAppManagerInterface::EStatusSeverity_Error);
		fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its agent disconnected during startup");

		return DMibErrorInstance("The agent of environment '{}' disconnected during startup"_f << _pEnvironment->m_Name).f_ExceptionPointer();
	}
}
