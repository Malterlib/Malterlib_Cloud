// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_WaitForEnvironmentIdle(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		CStopwatch Stopwatch{true};

		// Protect application updates from ordinary environment stops because interruption can leave files incomplete.
		while (true)
		{
			if (_pEnvironment->m_bDeleted)
				co_return {};

			bool bInProgress = false;
			for (auto &pApplication : mp_pThis->mp_Applications)
			{
				if (pApplication->m_Settings.m_LaunchEnvironment == _pEnvironment->m_Name && pApplication->f_IsInProgress())
				{
					bInProgress = true;
					break;
				}
			}

			if (_pEnvironment->m_nPendingInstalls)
				bInProgress = true;

			// Configuration can install OS packages. Stopping the agent during installation can leave its packages broken.
			if (_pEnvironment->m_nPendingAgentConfigurations || !_pEnvironment->m_AgentUpdateInProgress.f_IsEmpty())
				bInProgress = true;

			// Include update scripts in the idle check even after the application's operation scope has ended.
			if (_pEnvironment->m_nRunningScripts)
				bInProgress = true;

			if (!bInProgress)
				co_return {};

			if (Stopwatch.f_GetTime() > 1_hours)
				co_return DMibErrorInstance("Operations kept the applications of environment '{}' busy for an hour"_f << _pEnvironment->m_Name);

			co_await fg_Timeout(10.0);
		}
	}

	// Runs fp_WaitForEnvironmentIdle, closes the update admission, which the returned lease keeps closed, and waits again: the result of a wait
	// resumes its caller through the actor queue, where an update can be admitted first.
	TCFuture<CEnvironmentLease> CAppManagerActor::CEnvironmentManager::fp_CloseUpdateAdmissionWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		co_await fp_WaitForEnvironmentIdle(_pEnvironment);

		auto UpdateAdmissionClosed = _pEnvironment->f_CloseUpdateAdmission();

		co_await fp_WaitForEnvironmentIdle(_pEnvironment);

		co_return fg_Move(UpdateAdmissionClosed);
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_FindApplicationPreventingEnvironmentRestart(CEnvironment const &_Environment)
	{
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment != _Environment.m_Name)
				continue;

			if (fg_IsSet(pApplication->m_PreventRebootSensorFlags, CDistributedAppSensorReporter::ESensorInfoFlag::mc_AllPreventRebootFlags))
				return pApplication->m_Name;
		}

		return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_RestartEnvironmentWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		// Restarts that are requested while this one waits join it.
		if (_pEnvironment->m_bRestartWhenIdlePending)
			co_return {};

		_pEnvironment->m_bRestartWhenIdlePending = true;
		auto ClearRestartPending = g_OnScopeExit / [_pEnvironment]
			{
				_pEnvironment->m_bRestartWhenIdlePending = false;
			}
		;

		// A manual restart takes over the pending restart. A manual stop, removal or AppManager shutdown cancels it, since the shutdown stops the
		// environment itself. A manual stop cancels it from its start, before it marks the environment stopped manually, also one that was pending
		// when the restart was requested. A settings change while the restart waits doesn't cancel it.
		umint nStops = _pEnvironment->m_nStops;
		umint nManualStopRequests = _pEnvironment->m_nManualStopRequests;
		auto fSuperseded = [&]
			{
				return _pEnvironment->m_bDeleted
					|| _pEnvironment->m_bStopping
					|| _pEnvironment->m_bStoppedManually
					|| _pEnvironment->m_nManualStopRequests != nManualStopRequests
					|| _pEnvironment->m_nStops != nStops
					|| mp_pThis->mp_State.m_bStoppingApp
				;
			}
		;

		CStopwatch Stopwatch{true};

		// Run dependency handling after a restart attempt because applications could not launch while the environment was stopping.
		auto UpdateDependencies = g_OnScopeExit / [this]
			{
				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		// An application can request reboot prevention while the other operations finish, so check both together.
		auto fRestartPrevented = [&]
			{
				return !fp_FindApplicationPreventingEnvironmentRestart(*_pEnvironment).f_IsEmpty();
			}
		;

		while (true)
		{
			if (fSuperseded())
				co_return {};

			if (!fRestartPrevented())
			{
				co_await (fp_WaitForEnvironmentIdle(_pEnvironment) % CStr("Aborted the restart of environment '{}'"_f << _pEnvironment->m_Name));

				if (fSuperseded())
					co_return {};

				if (!fRestartPrevented())
					break;
			}

			if (Stopwatch.f_GetTime() > 1_hours)
				co_return DMibErrorInstance("Aborted the restart of environment '{}': its applications prevented the restart for an hour"_f << _pEnvironment->m_Name);

			co_await fg_Timeout(10.0);
		}

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Restarting environment '{}'", _pEnvironment->m_Name);

		{
			// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine through
			// the actor queue, where an update can be admitted first, so wait again with admission closed.
			auto UpdateAdmissionClosed = _pEnvironment->f_CloseUpdateAdmission();

			co_await (fp_WaitForEnvironmentIdle(_pEnvironment) % CStr("Aborted the restart of environment '{}'"_f << _pEnvironment->m_Name));

			if (fSuperseded())
				co_return {};

			// The agent application, or its parent, can have been removed during the wait. The environment could not start again without it, so it keeps running.
			auto pAgentApplication = fp_FindEnvironmentAgentApplication(*_pEnvironment);
			if (pAgentApplication ? pAgentApplication->f_IsRemoving() : !_pEnvironment->m_Settings.m_AgentApplication.f_IsEmpty())
				co_return DMibErrorInstance("Aborted the restart of environment '{}': its agent application was removed"_f << _pEnvironment->m_Name);

			// Coalesce requests that arrive before the stop. Clear the pending restart when the stop starts, so a later agent update can
			// request another restart once stopping is over.
			ClearRestartPending.f_Clear();
			_pEnvironment->m_bRestartWhenIdlePending = false;

			co_await fp_StopEnvironmentInternal(_pEnvironment);
		}

		// Check again after stopping because shutdown or an explicit operation may supersede this restart while it waits.
		if (_pEnvironment->m_bDeleted || _pEnvironment->m_bStoppedManually || _pEnvironment->m_nManualStopRequests != nManualStopRequests || mp_pThis->mp_State.m_bStoppingApp)
			co_return {};

		co_await f_EnsureEnvironmentStarted(_pEnvironment);

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::f_RestartEnvironmentsForAgentApplication(CStr const &_ApplicationName)
	{
		for (auto &pEnvironment : m_Environments)
		{
			auto pAgentApplication = fp_FindEnvironmentAgentApplication(*pEnvironment);
			if (!pAgentApplication || pAgentApplication->m_Name != _ApplicationName)
				continue;

			if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
				continue;

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Requesting restart of environment '{}' after updating agent application '{}'", pEnvironment->m_Name, _ApplicationName);

			f_RestartEnvironmentWhenIdle(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart environment after agent application update");
		}
	}
}
