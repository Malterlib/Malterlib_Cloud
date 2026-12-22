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

	// Reject a pull result if the runtime changed while the pull waited. The downloaded image belongs to the original runtime.
	CStr CAppManagerActor::CEnvironmentManager::fsp_CheckPullRuntime(CEnvironment const &_Environment, CEnvironmentSettings const &_PullSettings)
	{
		if ((_Environment.m_Settings.f_ChangedSettings(_PullSettings) & EEnvironmentSetting_ContainerRuntime) == EEnvironmentSetting_None)
			return {};

		return fg_Format("The container runtime of environment '{}' changed during the pull. Pull it again.", _Environment.m_Name);
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_CheckEnvironmentPull(TCSharedPointer<CEnvironment> const &_pEnvironment, CEnvironmentSettings const &_PullSettings)
	{
		// Refuse a pull during a Colima settings batch because acquiring a use can apply VM settings before the stop pass finishes.
		if (m_nColimaSettingsBatches && f_UsesColimaSystem(_pEnvironment))
			return fg_Format("The colima settings are being applied. Pull environment '{}' again when they are.", _pEnvironment->m_Name);

		return fsp_CheckPullRuntime(*_pEnvironment, _PullSettings);
	}

	auto CAppManagerActor::CEnvironmentManager::fp_ReplaceContainerAfterPull
		(
			TCSharedPointer<CEnvironment> _pEnvironment
			, fp64 _GuestDeferralsEnd
			, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure
		)
		-> TCFuture<void>
	{
		co_await (fp_WaitForEnvironmentIdle(_pEnvironment, _GuestDeferralsEnd, false, _pFileApplyClosure) % "Failed to wait for the environment applications");
		if (_pEnvironment->m_bDeleted)
			co_return DMibErrorInstance("The environment was removed");

		co_await (fp_StopEnvironmentInternal(_pEnvironment) % "Failed to stop environment");

		{
			auto ContainerSystemUse = co_await fp_EnsureContainerSystem(_pEnvironment);
			co_await fp_RemoveEnvironmentContainer(_pEnvironment);
		}

		_pEnvironment->m_InstanceState.m_ContainerFingerprint = {};
		_pEnvironment->m_InstanceState.m_ContainerMounts.f_Clear();
		co_await fp_UpdateEnvironmentJson(_pEnvironment);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_PullEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentPull"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Pull environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied pulling environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment pull, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment pull, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = m_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		if (!pEnvironment->m_Settings.f_Traits().m_bHasImagePull)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' is not a container environment", _Name));

		auto PullRuntimeSettings = pEnvironment->m_Settings;
		if (CStr Error = fp_CheckEnvironmentPull(pEnvironment, PullRuntimeSettings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		CStr PulledImage;

		// Limit each Colima use to runtime commands. Holding it through an idle wait or environment stop could block a VM restart those
		// operations need.
		{
			auto ContainerSystemUse = co_await (fp_EnsureContainerSystem(pEnvironment, true) % "Failed to start the container system" % Auditor);

			if (CStr Error = fp_CheckEnvironmentPull(pEnvironment, PullRuntimeSettings); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			// Runtime acquisition can restart Colima and replace the old container independently of this pull.
			PulledImage = pEnvironment->m_Settings.m_ContainerImage;
			co_await (fp_GetContainer(*pEnvironment)(&CContainerActor::f_PullImage) % "Failed to pull environment image" % Auditor);
		}

		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;

		// Recheck dependencies after replacement, including after failure. Release the file-apply closure first so deferred updates can
		// proceed.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		// Release update admission before restoring the environment.
		auto UpdateAdmissionClosed = co_await
			(
				fp_CloseUpdateAdmissionWhenIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor
			)
		;
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		bool bWasStarted = false;
		{
			if (CStr Error = fp_CheckEnvironmentPull(pEnvironment, PullRuntimeSettings); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			auto ContainerSystemUse = co_await (fp_EnsureContainerSystem(pEnvironment, true) % "Failed to start the container system" % Auditor);
			if (pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

			if (CStr Error = fp_CheckEnvironmentPull(pEnvironment, PullRuntimeSettings); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			// Record the state after the pull. Count a pending restart or batch restoration so this replacement can restore an environment
			// those operations leave to it.
			bWasStarted = pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bSettingsRestartPending || pEnvironment->m_nRestartsPending;

			// Reserve replacement by name before suspending so another removal cannot delete a new container under the same name.
			if (pEnvironment->m_bReplacingContainerAfterPull)
				co_return Auditor.f_Exception(fg_Format("A pull is already replacing the container for environment '{}'", _Name));

			if (pEnvironment->m_bRemoving)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' is being removed", _Name));

			pEnvironment->m_bReplacingContainerAfterPull = true;
		}

		// The restart within this command can reuse the image just pulled if the image reference still matches.
		pEnvironment->m_JustPulledImage = PulledImage;
		auto ClearJustPulledImage = g_OnScopeExit / [pEnvironment]
			{
				pEnvironment->m_JustPulledImage = {};
			}
		;

		TCAsyncResult<void> ReplaceResult;
		{
			auto ClearReplacing = g_OnScopeExit / [pEnvironment]
				{
					pEnvironment->m_bReplacingContainerAfterPull = false;
				}
			;

			ReplaceResult = co_await fp_ReplaceContainerAfterPull(pEnvironment, GuestDeferralsEnd, pFileApplyClosure).f_Wrap();
			if (!ReplaceResult && pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));
		}

		pFileApplyClosure.f_Clear();
		UpdateAdmissionClosed.f_Release();

		// Attempt to restore a previously active environment even when replacement fails, unless an intervening stop, removal or shutdown
		// supersedes it.
		if (bWasStarted && !pEnvironment->m_bStoppedManually && !pEnvironment->m_bDeleted && !pEnvironment->m_bRemoving && !mp_pThis->mp_Shutdown.f_IsShuttingDown())
		{
			auto StartResult = co_await f_EnsureEnvironmentStarted(pEnvironment).f_Wrap();
			if (!StartResult)
			{
				if (!ReplaceResult)
				{
					co_return Auditor.f_Exception
						(
							"Failed to replace the container: {}. Failed to start environment: {}"_f << ReplaceResult.f_GetExceptionStr() << StartResult.f_GetExceptionStr()
						)
					;
				}

				co_return Auditor.f_Exception("Failed to start environment: {}"_f << StartResult.f_GetExceptionStr());
			}
		}

		if (!ReplaceResult)
			co_return Auditor.f_Exception("Failed to replace the container: {}"_f << ReplaceResult.f_GetExceptionStr());

		if (CStr Error = fsp_CheckPullRuntime(*pEnvironment, PullRuntimeSettings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		Auditor.f_Info(fg_Format("Pulled the image for environment '{}'", _Name));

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
		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);

		// Wait again after closing update admission to catch work admitted before the first wait resumed. A superseding start releases the
		// closure immediately.
		pFileApplyClosure->f_CloseUpdateAdmission();

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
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
		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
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

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		// Count the restart until it ends, so a pull that takes over can recognize that it must restore the environment.
		CEnvironmentLease RestartPending;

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

			co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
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

			RestartPending = pEnvironment->f_HoldForRestart();

			co_await (fp_SetEnvironmentStoppedManually(pEnvironment, false) % "Failed to save environment state" % Auditor);

			co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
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
