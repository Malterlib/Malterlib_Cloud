// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CEnvironmentManager::fp_WaitForEnvironmentIdle
		(
			TCSharedPointer<CEnvironment> _pEnvironment
			, fp64 _GuestDeferralsEnd
			, bool _bOnlyWhileStarted
			, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure
		)
		-> TCFuture<void>
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		fp64 WaitStart = CAppManagerGuestDeferral::fs_Now();
		fp64 PreviousCheck = WaitStart;
		fp64 FileApplyWaitSeconds = 0.0;
		fp64 GuestDeferralsEnd = fg_Min(_GuestDeferralsEnd, WaitStart + CAppManagerGuestDeferral::mc_LimitSeconds);
		bool bGuest = _pEnvironment->m_Settings.f_Traits().m_bRunsInGuest;

		// At the guest deadline, close admission to new file applies and drain existing applies. Keep a caller-supplied closure through
		// later waits and the stop. A batch can share the same deadline across environments, and a superseded operation can release its
		// closure early.
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = _pFileApplyClosure;
		if (!pFileApplyClosure)
			pFileApplyClosure = fg_Construct();
		pFileApplyClosure->f_AddEnvironment(_pEnvironment);

		// Protect application updates from ordinary environment stops because interruption can leave files incomplete.
		while (true)
		{
			if (_pEnvironment->m_bDeleted || pFileApplyClosure->m_bEnded)
				co_return {};

			if (_bOnlyWhileStarted && !_pEnvironment->f_IsStarted())
				co_return {};

			fp64 Now = CAppManagerGuestDeferral::fs_Now();
			bool bGuestDeferralsEnded = bGuest && Now >= GuestDeferralsEnd;

			if (bGuestDeferralsEnded)
				pFileApplyClosure->f_Close();

			// Abort a guest start that would hold a stop or restart waiting. Mark the work deferred so an interrupted automatic update does
			// not count as a failed build.
			bool bAbortStart = pFileApplyClosure->m_bAbortsStarts && bGuest && _pEnvironment->m_bStarting;
			if (bAbortStart)
			{
				pFileApplyClosure->f_Close();
				_pEnvironment->f_AbortInstanceStart();
				_pEnvironment->f_EndAgentWaits();
			}

			bool bInProgress = false;
			for (auto &pApplication : mp_pThis->mp_Applications)
			{
				if (pApplication->m_Settings.m_LaunchEnvironment != _pEnvironment->m_Name || !pApplication->f_IsInProgress())
					continue;

				if (!bGuest || !pApplication->f_InProgressWaitsOnlyForGuest() || !bGuestDeferralsEnded)
				{
					bInProgress = true;
					break;
				}
			}

			if (_pEnvironment->m_nPendingInstalls > _pEnvironment->m_nPendingInstallGuestWaits || (_pEnvironment->m_nPendingInstalls && !bGuestDeferralsEnded))
				bInProgress = true;

			if (_pEnvironment->m_nPendingAgentConfigurations && !bGuestDeferralsEnded)
				bInProgress = true;

			if (!_pEnvironment->m_AgentUpdateInProgress.f_IsEmpty() && !bGuestDeferralsEnded)
				bInProgress = true;

			// Include update scripts in the idle check even after the application's operation scope has ended.
			if (_pEnvironment->m_nRunningScripts && !bGuestDeferralsEnded)
				bInProgress = true;

			// Wait for in-flight file-apply calls even after the guest deadline. Each call has a separate timeout on the host.
			bool bFileApplies = _pEnvironment->m_nFileApplies != 0;
			if (bFileApplies)
			{
				bInProgress = true;
				FileApplyWaitSeconds += Now - PreviousCheck;
			}

			if (!bInProgress)
				co_return {};

			PreviousCheck = Now;

			// Exclude only file-apply wait time from this idle check’s error timer.
			if (Now - WaitStart - FileApplyWaitSeconds > 1_hours && !bFileApplies)
				co_return DMibErrorInstance("Operations kept the applications of environment '{}' busy for an hour"_f << _pEnvironment->m_Name);

			co_await fg_Timeout(bAbortStart ? 1.0 : 10.0);
		}
	}

	// Wait for idle, close update admission and wait again for work admitted between actor turns. The returned lease keeps admission
	// closed.
	auto CAppManagerActor::CEnvironmentManager::fp_CloseUpdateAdmissionWhenIdle
		(
			TCSharedPointer<CEnvironment> _pEnvironment
			, fp64 _GuestDeferralsEnd
			, bool _bOnlyWhileStarted
			, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure
		)
		-> TCFuture<CEnvironmentLease>
	{
		co_await fp_WaitForEnvironmentIdle(_pEnvironment, _GuestDeferralsEnd, _bOnlyWhileStarted, _pFileApplyClosure);

		auto UpdateAdmissionClosed = _pEnvironment->f_CloseUpdateAdmission();

		co_await fp_WaitForEnvironmentIdle(_pEnvironment, _GuestDeferralsEnd, _bOnlyWhileStarted, _pFileApplyClosure);

		co_return fg_Move(UpdateAdmissionClosed);
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_FindApplicationPreventingEnvironmentRestart(CEnvironment const &_Environment)
	{
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment != _Environment.m_Name)
				continue;

			if (mp_pThis->mp_pRebootPrevention->f_ApplicationPreventsReboot(*pApplication, CAppManagerGuestDeferral::fs_Now()))
				return pApplication->m_Name;
		}

		return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_RestartEnvironmentWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		// Leave a VM owned by a window client with that client. Closing its session can restore a previously active environment.
		if (_pEnvironment->m_bWindowOpen)
			co_return DMibErrorInstance("Environment '{}' is open in a window. Close the window, and start the environment if it doesn't start by itself."_f << _pEnvironment->m_Name);

		// Restarts that are requested while this one waits join it.
		if (_pEnvironment->m_bRestartWhenIdlePending)
			co_return {};

		_pEnvironment->m_bRestartWhenIdlePending = true;
		auto ClearRestartPending = g_OnScopeExit / [_pEnvironment]
			{
				_pEnvironment->m_bRestartWhenIdlePending = false;
			}
		;

		// A manual restart takes over the pending restart. A manual stop, window session, removal or AppManager shutdown cancels it, since the
		// shutdown stops the environment itself. A manual stop cancels it from its start, before it marks the environment stopped manually, also one
		// that was pending when the restart was requested. A settings change while the restart waits doesn't cancel it.
		umint nStops = _pEnvironment->m_nStops;
		umint nManualStopRequests = _pEnvironment->m_nManualStopRequests;
		auto fSuperseded = [&]
			{
				return _pEnvironment->m_bDeleted
					|| _pEnvironment->m_bStopping
					|| _pEnvironment->m_bStoppedManually
					|| _pEnvironment->m_nManualStopRequests != nManualStopRequests
					|| _pEnvironment->f_ManualStopPending()
					|| _pEnvironment->m_bWindowOpen
					|| _pEnvironment->m_nStops != nStops
					|| mp_pThis->mp_State.m_bStoppingApp
				;
			}
		;

		CStopwatch Stopwatch{true};

		// Check sensor requests as well as running operations. Use one deadline for guest activity and requests, and stop accepting guest
		// deferrals after it expires.
		bool bGuest = _pEnvironment->m_Settings.f_Traits().m_bRunsInGuest;
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		auto fRestartPrevented = [&]
			{
				if (bGuest && CAppManagerGuestDeferral::fs_Now() >= GuestDeferralsEnd)
					return false;

				return !fp_FindApplicationPreventingEnvironmentRestart(*_pEnvironment).f_IsEmpty();
			}
		;

		// Keep the file-apply cutoff through the remaining idle checks and the stop, including while reboot prevention still defers the
		// restart.
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		pFileApplyClosure->m_bEndsWithManualStop = true;
		pFileApplyClosure->m_bEndsWithStop = true;
		pFileApplyClosure->f_AddEnvironment(_pEnvironment);

		// Release the closure before rechecking dependencies so deferred launches and updates see that admission has reopened.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		while (true)
		{
			if (fSuperseded())
				co_return {};

			if (!fRestartPrevented())
			{
				co_await (fp_WaitForEnvironmentIdle(_pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % CStr("Aborted the restart of environment '{}'"_f << _pEnvironment->m_Name));

				if (fSuperseded())
					co_return {};

				if (!fRestartPrevented())
					break;
			}

			if (!bGuest && Stopwatch.f_GetTime() > 1_hours)
				co_return DMibErrorInstance("Aborted the restart of environment '{}': its applications prevented the restart for an hour"_f << _pEnvironment->m_Name);

			co_await fg_Timeout(10.0);
		}

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Restarting environment '{}'", _pEnvironment->m_Name);

		CEnvironmentLease RestartPending;

		{
			// Close admission and check again for work admitted after the first wait. The closure can end early if another stop begins.
			pFileApplyClosure->f_CloseUpdateAdmission();

			co_await (fp_WaitForEnvironmentIdle(_pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % CStr("Aborted the restart of environment '{}'"_f << _pEnvironment->m_Name));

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

			RestartPending = _pEnvironment->f_HoldForRestart();

			pFileApplyClosure->m_bEndsWithStop = false;

			co_await fp_StopEnvironmentInternal(_pEnvironment);
		}

		pFileApplyClosure.f_Clear();

		// Check again after stopping because shutdown or an explicit operation may supersede this restart while it waits.
		if
		(
			_pEnvironment->m_bDeleted
			|| _pEnvironment->m_bStoppedManually
			|| _pEnvironment->m_nManualStopRequests != nManualStopRequests
			|| _pEnvironment->f_ManualStopPending()
			|| mp_pThis->mp_State.m_bStoppingApp
		)
		{
			co_return {};
		}

		co_await f_EnsureEnvironmentStarted(_pEnvironment);

		co_return {};
	}

	bool CAppManagerActor::CEnvironmentManager::f_EnvironmentRefusesUpdate(TCSharedPointer<CEnvironment> const &_pEnvironment, umint _nStops)
	{
		CStr StorageError;
		CAppManagerInterface::EStatusSeverity StorageSeverity;

		return _pEnvironment->f_RefusesFileApplies()
			|| _pEnvironment->m_nStops != _nStops
			|| _pEnvironment->m_bReplacingContainerAfterPull
			|| _pEnvironment->m_bStoppedManually
			|| f_EnvironmentWaitsForSettingsRestart(_pEnvironment)
			|| !f_EnvironmentStorageReady(*_pEnvironment, StorageError, StorageSeverity)
			|| (!_pEnvironment->f_IsStarted() && !f_EnvironmentMountsReady(*_pEnvironment, StorageError, StorageSeverity, nullptr))
		;
	}

	void CAppManagerActor::CEnvironmentManager::f_RestartEnvironmentsForAgentApplication(CStr const &_ApplicationName)
	{
		for (auto &pEnvironment : m_Environments)
		{
			auto pAgentApplication = fp_FindEnvironmentAgentApplication(*pEnvironment);
			if (!pAgentApplication || pAgentApplication->m_Name != _ApplicationName || f_ApplicationRemoteStorageEnvironment(*pAgentApplication))
				continue;

			if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
				continue;

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Requesting restart of environment '{}' after updating agent application '{}'", pEnvironment->m_Name, _ApplicationName);

			f_RestartEnvironmentWhenIdle(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart environment after agent application update");
		}
	}

	bool CAppManagerActor::CEnvironmentManager::f_ApplicationRunsInGuest(CApplication const &_Application)
	{
		auto *pEnvironment = m_Environments.f_FindEqual(_Application.m_Settings.m_LaunchEnvironment);
		return pEnvironment && (*pEnvironment)->m_Settings.f_Traits().m_bRunsInGuest;
	}

	// Classify by launch environment so a stop involving a host or Local application counts as host work.
	bool CAppManagerActor::CEnvironmentManager::f_StopWaitsOnlyForGuests(CApplication const &_Application)
	{
		TCSet<CApplication const *> Visited;
		return fp_StopWaitsOnlyForGuests(_Application, Visited);
	}

	// Track visited applications because dependencies can form cycles.
	bool CAppManagerActor::CEnvironmentManager::fp_StopWaitsOnlyForGuests(CApplication const &_Application, TCSet<CApplication const *> &o_Visited)
	{
		if (!o_Visited(&_Application).f_WasCreated())
			return true;

		if (!f_ApplicationRunsInGuest(_Application))
			return false;

		for (auto &pDependent : _Application.f_GetDependents())
		{
			if (!fp_StopWaitsOnlyForGuests(*pDependent, o_Visited))
				return false;
		}

		for (auto &Child : _Application.m_Children)
		{
			if (!fp_StopWaitsOnlyForGuests(Child, o_Visited))
				return false;
		}

		return true;
	}
}
