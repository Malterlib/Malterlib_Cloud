// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/AsyncDestroy>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_StartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStart"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Start environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied starting environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment start, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment start, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = m_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		// Check shutdown before changing the manual-stop flag or superseding a pending stop. Otherwise the next AppManager start could
		// launch an environment the operator stopped.
		if (mp_pThis->mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is stopping");

		// Restore the manual-stop flag if shutdown interrupts the explicit start and no overlapping start has since succeeded.
		bool bWasStoppedManually = pEnvironment->f_BeginStartKeepingStopMark();
		umint nExplicitStarts = pEnvironment->f_CountExplicitStart();
		umint nSucceededExplicitStarts = pEnvironment->m_nSucceededExplicitStarts;

		auto EndKeepingStopMark = g_OnScopeExit / [pEnvironment, bWasStoppedManually]
			{
				if (bWasStoppedManually)
					--pEnvironment->m_nStartsKeepingStopMark;
			}
		;

		auto KeepStopMarkAtShutdown = co_await fg_AsyncDestroyLogError
			(
				[this, pEnvironment, bWasStoppedManually, nExplicitStarts, nSucceededExplicitStarts]() -> TCFuture<void>
				{
					if
					(
						!bWasStoppedManually
						|| pEnvironment->m_nExplicitStarts != nExplicitStarts
						|| pEnvironment->m_nSucceededExplicitStarts != nSucceededExplicitStarts
						|| !mp_pThis->mp_State.m_bStoppingApp
					)
					{
						return g_Void;
					}

					return (fp_SetEnvironmentStoppedManually(pEnvironment, true) % ("Failed to keep environment '{}' stopped manually"_f << pEnvironment->m_Name)).f_Dispatch();
				}
			)
		;

		co_await (fp_SetEnvironmentStoppedManually(pEnvironment, false) % "Failed to save environment state" % Auditor);

		// Recheck dependencies after clearing a manual stop even if the explicit start fails. An application launch can make the
		// environment's storage available.
		auto UpdateDependencies = g_OnScopeExit / [this]
			{
				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		co_await (f_EnsureEnvironmentStarted(pEnvironment) % "Failed to start environment" % Auditor);

		// Recheck shutdown after ensuring the environment started. An already-running instance can make that call succeed during shutdown.
		if (mp_pThis->mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is stopping");

		KeepStopMarkAtShutdown.f_Clear();
		++pEnvironment->m_nSucceededExplicitStarts;

		Auditor.f_Info(fg_Format("Started environment '{}'", _Name));

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_StopEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStop"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Stop environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied stopping environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment stop, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment stop, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = m_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		pEnvironment->f_CountManualStopRequest();

		// An explicit start or restart during the idle wait supersedes this stop, including before the manual-stop flag is saved.
		umint nExplicitStarts = pEnvironment->m_nExplicitStarts;
		auto fStartedMeanwhile = [&]
			{
				return pEnvironment->m_nExplicitStarts != nExplicitStarts;
			}
		;

		// Pass the same guest deadline across idle waits, saves and the eventual stop.
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		pFileApplyClosure->m_bEndsWithExplicitStart = true;
		pFileApplyClosure->m_bAbortsStarts = true;

		// Recheck dependencies after releasing the closure. A manual stop supersedes scheduled restarts and allows deferred work to see the
		// revised state.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		pFileApplyClosure->f_AddEnvironment(pEnvironment);
		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);

		// Wait again after closing update admission to catch work admitted before the first wait resumed. A superseding start releases the
		// closure immediately.
		pFileApplyClosure->f_CloseUpdateAdmission();

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		// Recheck the agent before requesting shutdown of a VM owned by a window client. The host cannot stop that VM directly.
		auto fWindowAgentError = [&]() -> CStr
			{
				if (pEnvironment->m_bWindowOpen && !pEnvironment->m_AgentInterface)
					return fg_Format("Environment '{}' runs in a window and its agent is not connected. Close the window, and stop the environment again if it starts by itself.", _Name);

				return {};
			}
		;

		if (CStr Error = fWindowAgentError(); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (fStartedMeanwhile())
			co_return Auditor.f_Exception(fg_Format("A start superseded the stop request for environment '{}'", _Name));

		// Save the manual-stop flag before stopping applications so dependency processing cannot bring the environment back. A failed stop
		// can leave the flag set.
		co_await (fp_SetEnvironmentStoppedManually(pEnvironment, true) % "Failed to save environment state" % Auditor);

		// Check idle state after saving because work started during the save can still need to finish.
		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		if (!pEnvironment->m_bStoppedManually || fStartedMeanwhile())
			co_return Auditor.f_Exception(fg_Format("A start superseded the stop request for environment '{}'", _Name));

		if (CStr Error = fWindowAgentError(); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		co_await (fp_StopEnvironmentInternal(pEnvironment) % "Failed to stop environment" % Auditor);

		if (pEnvironment->m_StatusSeverity == CAppManagerInterface::EStatusSeverity_Error)
			pEnvironment->f_SetStatus("Stopped", CAppManagerInterface::EStatusSeverity_Warning);

		Auditor.f_Info(fg_Format("Stopped environment '{}'", _Name));

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_RestartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentRestart"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Restart environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied restarting environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment restart, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment restart, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = m_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;
		umint nManualStopRequests = pEnvironment->m_nManualStopRequests;

		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		pFileApplyClosure->m_bEndsWithManualStop = true;
		pFileApplyClosure->m_bAbortsStarts = true;

		// Release the file-apply closure before rechecking dependencies at the end of the restart.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		// Restore a cleared manual-stop flag if shutdown interrupts the restart and no explicit start has since succeeded.
		bool bWasStoppedManually = false;
		umint nExplicitStarts = 0;
		umint nSucceededExplicitStarts = 0;
		auto EndKeepingStopMark = g_OnScopeExit / [pEnvironment, &bWasStoppedManually]
			{
				if (bWasStoppedManually)
					--pEnvironment->m_nStartsKeepingStopMark;
			}
		;

		auto KeepStopMarkAtShutdown = co_await fg_AsyncDestroyLogError
			(
				[this, pEnvironment, &bWasStoppedManually, &nExplicitStarts, &nSucceededExplicitStarts]() -> TCFuture<void>
				{
					if
					(
						!bWasStoppedManually
						|| pEnvironment->m_nExplicitStarts != nExplicitStarts
						|| pEnvironment->m_nSucceededExplicitStarts != nSucceededExplicitStarts
						|| !mp_pThis->mp_State.m_bStoppingApp
					)
					{
						return g_Void;
					}

					return (fp_SetEnvironmentStoppedManually(pEnvironment, true) % ("Failed to keep environment '{}' stopped manually"_f << pEnvironment->m_Name)).f_Dispatch();
				}
			)
		;

		{
			// Close update admission after the idle wait and repeat the check. Keep it closed through the restart's stop unless a competing
			// manual stop supersedes the restart.
			pFileApplyClosure->f_CloseUpdateAdmission();

			co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
			if (pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

			// Check for a later stop before recording an explicit start. The earlier restart must not supersede that stop.
			if (pEnvironment->m_nManualStopRequests != nManualStopRequests)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was stopped while it waited to restart", _Name));

			// Refuse restart while a window client owns the VM. The host could request shutdown but could not restart that client's
			// instance.
			auto fWindowOpenError = [&]
				{
					return Auditor.f_Exception(fg_Format("Environment '{}' is open in a window. Close the window, and start the environment if it doesn't start by itself.", _Name));
				}
			;
			if (pEnvironment->m_bWindowOpen)
				co_return fWindowOpenError();

			if (mp_pThis->mp_State.m_bStoppingApp)
				co_return Auditor.f_Exception("The AppManager is stopping");

			bool bClearsStopMark = pEnvironment->m_bStoppedManually;
			bWasStoppedManually = pEnvironment->f_BeginStartKeepingStopMark();
			nExplicitStarts = pEnvironment->f_CountExplicitStart();
			nSucceededExplicitStarts = pEnvironment->m_nSucceededExplicitStarts;

			co_await (fp_SetEnvironmentStoppedManually(pEnvironment, false) % "Failed to save environment state" % Auditor);

			co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
			if (pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

			// A later manual stop supersedes this restart even if another explicit operation then supersedes that stop.
			if (pEnvironment->m_bStoppedManually || pEnvironment->m_nManualStopRequests != nManualStopRequests)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was stopped while it waited to restart", _Name));

			if (pEnvironment->m_bWindowOpen)
			{
				// Restore the manual-stop flag only if this restart cleared it and no later explicit start superseded it.
				if (bClearsStopMark && pEnvironment->m_nExplicitStarts == nExplicitStarts)
					co_await (fp_SetEnvironmentStoppedManually(pEnvironment, true) % "Failed to save environment state" % Auditor);

				co_return fWindowOpenError();
			}

			co_await (fp_StopEnvironmentInternal(pEnvironment) % "Failed to stop environment" % Auditor);
		}

		pFileApplyClosure.f_Clear();

		// Check again after the stop completes so a later manual stop can prevent the restart from launching.
		if (pEnvironment->m_nManualStopRequests != nManualStopRequests)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was stopped while it restarted", _Name));

		co_await (f_EnsureEnvironmentStarted(pEnvironment) % "Failed to start environment" % Auditor);

		if (mp_pThis->mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is stopping");

		KeepStopMarkAtShutdown.f_Clear();
		++pEnvironment->m_nSucceededExplicitStarts;

		Auditor.f_Info(fg_Format("Restarted environment '{}'", _Name));

		co_return {};
	}
}
