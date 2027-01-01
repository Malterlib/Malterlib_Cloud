// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>
#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::fp_ScheduleRelaunchApp(TCSharedPointer<CApplication> const &_pApplication)
	{
		_pApplication->f_Clear();
		_pApplication->m_bPreventLaunch_DelayAfterFailure = true;
		fg_OneshotTimer
			(
				mp_RelaunchDelay
				, [this, _pApplication]() -> TCFuture<void>
				{
					_pApplication->m_bPreventLaunch_DelayAfterFailure = false;
					fp_UpdateApplicationDependencies();

					co_return {};
				}
			)
		;
	}

	// Advance the sequence before destroying the old registration so its cleanup cannot clear a newer registration.
	void CAppManagerActor::fp_DiscardPreviousAppInterface(CApplication &_Application)
	{
		if (!_Application.m_AppInterface)
			return;

		++_Application.m_AppInterfaceAssignSequence;
		_Application.m_AppInterface.f_Destroy().f_DiscardResult();
		_Application.m_AppInterface.f_Clear();
	}

	auto CAppManagerActor::fp_LaunchAppInternal(TCSharedPointer<CApplication> _pApplication, bool _bOpenEncryption) -> TCFuture<CAppLaunchResult>
	{
		DCheck(!_pApplication->m_bLaunching);

		if (!_pApplication->m_ProcessLaunch.f_IsOfType<void>() || _pApplication->m_bLaunched)
			co_return DMibErrorInstance("Application is already launched");

		if (_pApplication->m_bDeleted || _pApplication->m_bForceRemoving)
			co_return DMibErrorInstance("Application deleted");

		CStr Status;
		CAppManagerInterface::EStatusSeverity Severity;
		bool bNeedsEncryption = false;
		if (!_pApplication->f_DependenciesSatisfied(Status, Severity, bNeedsEncryption))
		{
			fp_SetAppLaunchStatus(_pApplication, Status, Severity);
			co_return DMibErrorInstance(fg_Format("Dependencies not satisfied: {}", Status));
		}

		_pApplication->m_bLaunching = true;
		_pApplication->m_bStopped = false;

		// Keep the incomplete-stop state while an environment is associated with the previous launch. The agent can return the launch ID of a matching process.
		if (!_pApplication->m_pLaunchedEnvironment)
			_pApplication->m_bStopIncomplete = false;

		_pApplication->m_bDistributedStartupFinished = false;
		TCSharedPointer<CLaunchState> pState = fg_Construct();
		pState->m_Cleanup = fg_OnScopeExitShared
			(
				[_pApplication]
				{
					if (!_pApplication->m_bDistributedStartupFinished)
						_pApplication->m_AppInterface.f_Clear();
					_pApplication->m_bLaunching = false;
					if (!_pApplication->m_OnLaunchFinished.f_IsEmpty())
					{
						auto fOnFinished = _pApplication->m_OnLaunchFinished.f_Pop();
						fOnFinished(false);
					}
				}
			)
		;

		if (_bOpenEncryption)
		{
			auto Result = co_await (fp_ChangeEncryption(_pApplication, EEncryptOperation_Open, false) % "Failed to open encryption").f_Wrap();
			if (!Result)
			{
				fp_OnLaunchFailed(_pApplication, Result.f_GetExceptionStr());

				co_return Result.f_GetException();
			}

			// Recheck on resume because a forced removal can begin or finish while this launch waits
			if (_pApplication->f_IsRemoving())
				co_return DMibErrorInstance("Application deleted");

			if (_pApplication->m_bStopped)
				co_return DMibErrorInstance("Application was stopped while opening its encrypted storage");
		}

		// Install application dependencies where the executable runs. Pre-update and post-update scripts run before the launch installs
		// new application dependencies. A self-update source does not launch an application executable.
		if (_pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty() && !_pApplication->m_Settings.m_bSelfUpdateSource && !_pApplication->m_Settings.m_Executable.f_IsEmpty())
		{
			if (_pApplication->m_Settings.m_bBackupEnabled && !_pApplication->m_BackupClient)
				fp_ApplicationStartBackup(_pApplication);

			co_await fp_LaunchApp_InstallOSDependencies(_pApplication);

			// A forced removal ends the running updates before it stops the applications
			if (_pApplication->f_IsRemoving())
				co_return DMibErrorInstance("Application deleted");

			if (_pApplication->m_bStopped)
				co_return DMibErrorInstance("Application was stopped while installing its OS dependencies");
		}

		auto &Application = *_pApplication;

		if (Application.m_Settings.m_bSelfUpdateSource)
			co_return co_await fp_LaunchSelfUpdateSource(_pApplication);

		if (Application.m_Settings.m_Executable.f_IsEmpty())
		{
			fp_AppLaunchStateChanged(_pApplication, "No exe", CAppManagerInterface::EStatusSeverity_None);
			_pApplication->m_bLaunched = true;
			co_return CAppLaunchResult{};
		}

		// Check immediately before launching because an application that starts after shutdown collects its stop list could escape both
		// stop passes.
		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			co_return DMibErrorInstance("The AppManager is shutting down");

		// Move the last reference to the launch state into the launch function. If cleanup runs after the function returns, it can clear an interface
		// the application registered in the meantime. Shutdown needs that interface to call the application's pre-stop hook.
		if (!Application.m_Settings.m_LaunchEnvironment.f_IsEmpty())
			co_return co_await fp_LaunchApp_InEnvironment(_pApplication, fg_Move(pState));

		if (Application.m_Settings.m_AppManagerVersion < mcp_CurrentAppMangerVersion)
		{
			fp_AppLaunchStateChanged(_pApplication, "Upgrading app manager version", CAppManagerInterface::EStatusSeverity_Warning);

			co_await fp_UpdateAppManagerApplicationVersion(_pApplication, Application.m_Settings.m_AppManagerVersion);

			Application.m_Settings.m_AppManagerVersion = mcp_CurrentAppMangerVersion;
			co_await fp_UpdateApplicationJson(_pApplication);

			if (_pApplication->f_IsRemoving())
				co_return DMibErrorInstance("Application deleted");

			if (_pApplication->m_bStopped)
				co_return DMibErrorInstance("Application was stopped while its settings were upgraded");
		}

		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			co_return DMibErrorInstance("The AppManager is shutting down");

		fp_AppLaunchStateChanged(_pApplication, "Launching", CAppManagerInterface::EStatusSeverity_Warning);

		if (Application.m_Settings.m_bBackupEnabled && !Application.m_BackupClient)
			fp_ApplicationStartBackup(_pApplication);

		fp_DiscardPreviousAppInterface(Application);

		if (Application.m_Settings.m_bLaunchInProcess)
			co_return co_await fp_LaunchInProcess(_pApplication, fg_Move(pState));

		co_return co_await fp_LaunchProcess(_pApplication, fg_Move(pState));
	}

	void CAppManagerActor::fp_OnLaunchFailed(TCSharedPointer<CApplication> const &_pApplication, CStr const &_Error)
	{
		// Keep the status of a stop that began during the launch
		if (_pApplication->m_bStopped)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The launch of application '{}' ended after its stop: {}", _pApplication->m_Name, _Error);

			return;
		}

		fp_AppLaunchStateChanged(_pApplication, _Error, CAppManagerInterface::EStatusSeverity_Error);

		if (!_pApplication->m_bDeleted)
			fp_ScheduleRelaunchApp(_pApplication);
	}

	TCFuture<void> CAppManagerActor::fp_LaunchApp_InstallOSDependencies(TCSharedPointer<CApplication> _pApplication)
	{
		auto OnResume = co_await fg_OnResume
			(
				[_pApplication]() -> CExceptionPointer
				{
					if (_pApplication->m_bDeleted)
						return DMibErrorInstance("Application deleted");

					return {};
				}
			)
		;

		auto Result = co_await fp_EnsureOSDependencies(_pApplication).f_Wrap();

		if (_pApplication->m_bStopped)
		{
			if (!Result)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", Result.f_GetExceptionStr());

			co_return DMibErrorInstance("Application was stopped while installing its OS dependencies");
		}

		if (!Result)
		{
			fp_OnLaunchFailed(_pApplication, Result.f_GetExceptionStr());

			co_return Result.f_GetException();
		}

#ifdef DPlatformFamily_Linux
		if (!_pApplication->m_LowPortExecutablesToGrant.f_IsEmpty())
		{
			co_await fp_LaunchApp_GrantLowPortExecutables(_pApplication);

			if (_pApplication->m_bStopped)
				co_return DMibErrorInstance("Application stopped while assigning low-port capabilities");
		}
#endif

		co_return {};
	}

#ifdef DPlatformFamily_Linux
	// Retry pending capability grants after installing dependencies, which can supply setcap.
	TCFuture<void> CAppManagerActor::fp_LaunchApp_GrantLowPortExecutables(TCSharedPointer<CApplication> _pApplication)
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		auto HandledResult = co_await
			(
				g_Dispatch(BlockingActorCheckout) / [Directory = _pApplication->f_GetDirectory(), ToGrant = _pApplication->m_LowPortExecutablesToGrant]()
				{
					return fsp_GrantLowPortExecutables(Directory, ToGrant);
				}
			)
			.f_Wrap()
		;

		if (_pApplication->m_bDeleted)
			co_return {};

		if (!HandledResult)
			fg_Move(HandledResult) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to grant low-port capabilities");
		else if (!HandledResult->f_IsEmpty())
		{
			// Remove only entries matching the retry pass's digest because another install can update the pending list while this pass
			// waits.
			for (auto &Digest : *HandledResult)
			{
				auto &Executable = HandledResult->fs_GetKey(Digest);
				if (auto *pCurrent = _pApplication->m_LowPortExecutablesToGrant.f_FindEqual(Executable); pCurrent && *pCurrent == Digest)
					_pApplication->m_LowPortExecutablesToGrant.f_Remove(pCurrent);
			}

			co_await fp_UpdateApplicationJson(_pApplication).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save application state");
		}

		co_return {};
	}

	auto CAppManagerActor::fsp_GrantLowPortExecutables(CStr const &_Directory, TCMap<CStr, CStr> const &_ToGrant) -> TCMap<CStr, CStr>
	{
		// Drop grants that succeeded or whose executable is no longer eligible. Keep exceptions pending for another attempt.
		TCMap<CStr, CStr> Handled;
		for (auto &Digest : _ToGrant)
		{
			auto &Executable = _ToGrant.fs_GetKey(Digest);
			try
			{
				CStr ExecutablePath = fg_AppManager_InstalledLowPortExecutablePath(_Directory, Executable, Digest);
				if (!ExecutablePath.f_IsEmpty())
					CProcessLaunch::fs_LaunchTool("setcap", {"cap_net_bind_service=ep", ExecutablePath});

				Handled[Executable] = Digest;
			}
			catch (CException const &_Exception)
			{
				[[maybe_unused]] auto &Exception = _Exception;
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to grant low-port capabilities to '{}'. {}", _Directory / Executable, Exception);
			}
		}

		return Handled;
	}
#endif

	auto CAppManagerActor::fp_LaunchApp_InEnvironment(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CLaunchState> _pState) -> TCFuture<CAppLaunchResult>
	{
		auto &Application = *_pApplication;

		auto *pFindEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(Application.m_Settings.m_LaunchEnvironment);
		if (!pFindEnvironment)
		{
			CStr Error = "Cannot launch: no such environment '{}'. Add it with --environment-add."_f << Application.m_Settings.m_LaunchEnvironment;

			fp_OnLaunchFailed(_pApplication, Error);

			co_return DMibErrorInstance(Error);
		}

		fp_AppLaunchStateChanged(_pApplication, "Launching in environment '{}'"_f << Application.m_Settings.m_LaunchEnvironment, CAppManagerInterface::EStatusSeverity_Warning);

		if (Application.m_Settings.m_bBackupEnabled && !Application.m_BackupClient)
			fp_ApplicationStartBackup(_pApplication);

		co_return co_await mp_pEnvironmentManager->f_LaunchAppInEnvironment(_pApplication, *pFindEnvironment, fg_Move(_pState));
	}

	auto CAppManagerActor::fp_LaunchApp(TCSharedPointer<CApplication> _pApplication, bool _bOpenEncryption) -> TCFuture<CAppLaunchResult>
	{
		if (_pApplication->m_bLaunching)
		{
			TCPromiseFuturePair<CAppLaunchResult> Promise;
			_pApplication->m_OnLaunchFinished.f_Insert
				(
					[this, Promise = fg_Move(Promise.m_Promise), _pApplication, _bOpenEncryption](bool _bAborted) mutable
					{
						if (_bAborted)
						{
							Promise.f_SetException(DMibErrorInstance("Application was deleted or shut down before app could attempt launching"));
							return;
						}

						DCheck(!_pApplication->m_bLaunching);
						fp_LaunchAppInternal(_pApplication, _bOpenEncryption) > fg_Move(Promise);
					}
				)
			;
			co_return co_await fg_Move(Promise.m_Future);
		}

		co_return co_await fp_LaunchAppInternal(_pApplication, _bOpenEncryption);
	}
}
