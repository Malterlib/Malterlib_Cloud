// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CEnvironmentAgentRole::CInterface::f_GetAgentInfo() -> TCFuture<CAgentInfo>
	{
		CAgentInfo Info;
		Info.m_Platform = DMalterlibCloudPlatform;
		Info.m_PlatformFamily = DMibStringize(DPlatformFamily);

		co_return fg_Move(Info);
	}

	TCFuture<CStr> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_LaunchApplication(CEnvironmentLaunch _Launch)
	{
		auto pThis = m_pThis;

		if (_Launch.m_Name.f_IsEmpty() || _Launch.m_Executable.f_IsEmpty())
			co_return DMibErrorInstance("Invalid launch of application in environment: name and executable are required");

		while (true)
		{
			auto *pStopping = pThis->mp_Applications.f_FindEqual(_Launch.m_Name);
			if (!pStopping || !(*pStopping)->m_bPendingStop)
				break;

			auto pStoppingApplication = *pStopping;
			auto StopResult = co_await pStoppingApplication->m_OnStops.f_Insert().f_Future().f_Wrap();
			if (!StopResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Stop of '{}' before its launch failed: {}", _Launch.m_Name, StopResult.f_GetExceptionStr());
		}

		auto *pFindApplication = pThis->mp_Applications.f_FindEqual(_Launch.m_Name);
		if (pFindApplication)
		{
			auto pExisting = *pFindApplication;
			if (pExisting->f_IsLaunched() || pExisting->m_bLaunching)
			{
				auto &ExistingSettings = pExisting->m_Settings;

				bool bSameLaunch
					= pExisting->m_DirectoryOverride == _Launch.m_Directory
					&& ExistingSettings.m_Executable == _Launch.m_Executable
					&& ExistingSettings.m_ExecutableParameters == _Launch.m_Parameters
					&& ExistingSettings.m_RunAsUser == _Launch.m_RunAsUser
					&& ExistingSettings.m_RunAsGroup == _Launch.m_RunAsGroup
					&& ExistingSettings.m_bDistributedApp == _Launch.m_bDistributedApp
				;

				// Keep the old launch ID when the process survives so its registration can still match.
				if (bSameLaunch)
					co_return fg_TempCopy(pExisting->m_EnvironmentHostLaunchID);

				co_return DMibErrorInstance("Application '{}' is already launched in the environment with different settings"_f << _Launch.m_Name);
			}

			pExisting->f_Delete();
			pThis->mp_Applications.f_Remove(_Launch.m_Name);
		}

		auto pApplication = pThis->mp_Applications[_Launch.m_Name] = fg_Construct(_Launch.m_Name, pThis);

		auto &Application = *pApplication;
		Application.m_bEphemeral = true;

		// Block dependency processing from launching the entry before preparation completes.
		Application.m_bPreventLaunch_User = true;
		Application.m_DirectoryOverride = _Launch.m_Directory;
		Application.m_EnvironmentHostAddress = _Launch.m_InterfaceAddress;
		Application.m_EnvironmentHostLaunchID = _Launch.m_LaunchID;

		auto &Settings = Application.m_Settings;
		Settings.m_Executable = _Launch.m_Executable;
		Settings.m_ExecutableParameters = _Launch.m_Parameters;
		Settings.m_RunAsUser = _Launch.m_RunAsUser;
		Settings.m_RunAsGroup = _Launch.m_RunAsGroup;
		Settings.m_bRunAsUserHasShell = _Launch.m_bRunAsUserHasShell;
#ifdef DPlatformFamily_Windows
		Settings.m_RunAsUserPassword = _Launch.m_RunAsUserPassword;
#endif
		Settings.m_bDistributedApp = _Launch.m_bDistributedApp;
		Settings.m_OSDependencies = fg_Move(_Launch.m_OSDependencies);
		Settings.m_bBackupEnabled = false;
		Settings.m_bAutoUpdate = false;

		co_await pThis->mp_pEnvironmentAgent->fp_PrepareLaunch(pApplication, _Launch.m_LowPortExecutables);

		if (pApplication->m_bDeleted)
			co_return DMibErrorInstance("Application was deleted while launching");

		pApplication->m_bPreventLaunch_User = false;
		CAppLaunchResult Result = co_await pThis->fp_LaunchApp(pApplication, false);

		if (Result.m_StartupError)
		{
			co_await pThis->mp_pEnvironmentAgent->fp_RemoveFailedLaunch(pApplication);

			co_return DMibErrorInstance(fg_Move(Result.m_StartupError));
		}

		co_return fg_Move(_Launch.m_LaunchID);
	}

	// Supplies what the application needs to launch: its OS dependencies, its user and group, and the capabilities of its files. Fails
	// when the entry is removed or replaced meanwhile. The launch itself is made outside this function, so that its failure can stop and remove
	// the entry.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::fp_PrepareLaunch(TCSharedPointer<CApplication> _pApplication, TCVector<CStr> _LowPortExecutables)
	{
		CStr Directory = _pApplication->m_DirectoryOverride;

		auto OnResume = co_await fg_OnResume
			(
				[_pApplication]() -> CExceptionPointer
				{
					if (_pApplication->m_bDeleted)
						return DMibErrorInstance("Application was deleted while launching");

					return {};
				}
			)
		;

		// Install dependencies first because they can supply the account and capability tools used next.
		co_await (mp_pThis->fp_EnsureOSDependencies(_pApplication) % "Failed to install the OS dependencies of the application");

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [Settings = _pApplication->m_Settings, Directory, pUniqueUserGroup = mp_pThis->mp_pUniqueUserGroup]()
						{
							fsp_CreateApplicationUserGroup
								(
									Settings
									, [](CStr const &_Info)
									{
										DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment agent launch: {}", _Info);
									}
									, Directory / ".home"
									, pUniqueUserGroup
								)
							;
						}
					)
					% "Failed to prepare the user and group for application in environment"
				)
			;
		}

#ifdef DPlatformFamily_Linux
		// Application dependencies can supply setcap.
		if (!_LowPortExecutables.f_IsEmpty())
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [Directory, _LowPortExecutables]()
						{
							fsp_SetLowPortExecutableCapabilities(Directory, _LowPortExecutables);
						}
					)
					% "Failed to set the capabilities of the low port executables"
				)
			;
		}
#endif

		co_return {};
	}

	// Remove the failed temporary entry so the agent can accept the host's next launch attempt.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::fp_RemoveFailedLaunch(TCSharedPointer<CApplication> _pApplication)
	{
		if (_pApplication->m_bDeleted)
			co_return {};

		co_await _pApplication->f_Stop(EStopFlag_PreventLaunchUser).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop application after failed environment launch");

		_pApplication->f_AbortPendingLaunches();
		_pApplication->f_Delete();

		auto *pFindCurrent = mp_pThis->mp_Applications.f_FindEqual(_pApplication->m_Name);
		if (pFindCurrent && *pFindCurrent == _pApplication)
			mp_pThis->mp_Applications.f_Remove(_pApplication->m_Name);

		co_return {};
	}

	TCFuture<uint32> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_StopApplication(CStr _Name)
	{
		co_return co_await m_pThis->mp_pEnvironmentAgent->fp_StopApplication(_Name, false);
	}

	TCFuture<uint32> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_TerminateApplication(CStr _Name)
	{
		co_return co_await m_pThis->mp_pEnvironmentAgent->fp_StopApplication(_Name, true);
	}

	TCFuture<uint32> CAppManagerActor::CEnvironmentAgentRole::fp_StopApplication(CStr _Name, bool _bTerminate)
	{
		auto pThis = mp_pThis;

		auto *pFindApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pFindApplication)
			co_return 0;

		auto pApplication = *pFindApplication;

		// Begin the stop before sending termination so the resulting exit is not treated as an unexpected crash.
		auto StopFuture = pApplication->f_Stop(EStopFlag_PreventLaunchUser);

		if (_bTerminate && pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInterfaceLaunchActor>>())
		{
			co_await fg_TempCopy(pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>())(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to terminate an application")
			;
		}

		uint32 ExitStatus = co_await fg_Move(StopFuture);

		// Recheck that the entry is the same one after the stop suspends.
		if (!pApplication->m_bDeleted)
		{
			pApplication->f_AbortPendingLaunches();
			pApplication->f_Delete();
		}

		if (auto *pCurrent = pThis->mp_Applications.f_FindEqual(_Name); pCurrent && *pCurrent == pApplication)
			pThis->mp_Applications.f_Remove(_Name);

		co_return ExitStatus;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_RunScript(CEnvironmentScript _Script)
	{
		auto pThis = m_pThis;

		_Script.m_RunAsUser = pThis->mp_pUniqueUserGroup->f_GetUser(_Script.m_RunAsUser);
		_Script.m_RunAsGroup = pThis->mp_pUniqueUserGroup->f_GetGroup(_Script.m_RunAsGroup);

		CStrSecure RunAsUserPassword = fg_Move(_Script.m_RunAsUserPassword);
		co_return co_await pThis->fp_RunBashScript(fg_Move(_Script), fg_Move(RunAsUserPassword), mcp_EnvironmentScriptTimeout);
	}
}
