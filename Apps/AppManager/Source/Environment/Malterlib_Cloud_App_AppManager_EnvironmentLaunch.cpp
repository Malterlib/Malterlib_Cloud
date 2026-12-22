// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CEnvironmentManager::f_LaunchAppInEnvironment
		(
			TCSharedPointer<CApplication> _pApplication
			, TCSharedPointer<CEnvironment> _pEnvironment
			, TCSharedPointer<CLaunchState> _pState
		)
		-> TCFuture<CAppLaunchResult>
	{
		// Keep the interface of an application that still runs if the launch ends before the agent is asked
		_pApplication->m_bDistributedStartupFinished = !!_pApplication->m_AppInterface;

		if (auto pException = fp_CheckNotStoppedManually(_pApplication, *_pEnvironment))
			co_return pException;

		bool bGuestWait = _pEnvironment->m_Settings.f_Traits().m_bRunsInGuest;
		if (bGuestWait)
			++_pApplication->m_nGuestWaits;
		auto EndGuestWait = g_OnScopeExit / [_pApplication, bGuestWait]
			{
				if (bGuestWait)
					--_pApplication->m_nGuestWaits;
			}
		;

		CEnvironmentLaunchPreparation Preparation;

		// Let the launch reply complete outside the abort check so a removal that occurs during launch can still clean up the resulting
		// process.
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

			auto PreparationResult = co_await fp_PrepareEnvironmentLaunch(_pApplication, _pEnvironment).f_Wrap();
			if (!PreparationResult)
			{
				co_await fp_WaitForPendingAppStop(_pApplication);

				co_return PreparationResult.f_GetException();
			}

			Preparation = fg_Move(*PreparationResult);

			// Wait for configuration immediately before launch. Repeat the wait if a settings change queued another configuration while
			// this one was pending.
			auto ConfigureResult = co_await f_WaitForEnvironmentAgentConfiguration(_pEnvironment).f_Wrap();
			while (ConfigureResult && _pEnvironment->m_nPendingAgentConfigurations)
				ConfigureResult = co_await f_WaitForEnvironmentAgentConfiguration(_pEnvironment).f_Wrap();

			co_await fp_WaitForPendingAppStop(_pApplication);

			if (!ConfigureResult)
			{
				if (fp_LeaveLaunchToStop(*_pApplication))
					co_return DMibErrorInstance("Application was stopped while its environment was prepared");

				mp_pThis->fp_OnLaunchFailed(_pApplication, "Failed to configure environment '{}': {}"_f << _pEnvironment->m_Name << ConfigureResult.f_GetExceptionStr());

				co_return ConfigureResult.f_GetException();
			}
		}

		// Recheck after waiting for the agent to start and configure. A stop could have run before AppManager sent the launch.
		if (fp_LeaveLaunchToStop(*_pApplication))
			co_return DMibErrorInstance("Application was stopped while its environment was prepared");

		// Refuse new launches after shutdown or direct destruction starts. The stop pass may already have collected the applications it
		// handles.
		if (mp_pThis->mp_State.m_bStoppingApp || mp_pThis->mp_Shutdown.f_RefusesLaunches())
			co_return DMibErrorInstance("The AppManager is shutting down");

		CStr NewLaunchID = fg_RandomID();
		_pApplication->m_LaunchID = NewLaunchID;
		umint AppInterfaceAssignSequence = _pApplication->m_AppInterfaceAssignSequence;

		auto Launch = fp_MakeEnvironmentLaunch(*_pApplication, *_pEnvironment, fg_Move(Preparation));

		if (auto pException = fp_CheckNotStoppedManually(_pApplication, *_pEnvironment))
			co_return pException;

		// Recheck the connection and record the association before launching so a later disconnect or environment stop includes the
		// application.
		if (!_pEnvironment->f_IsStarted() || _pEnvironment->m_bStopping)
		{
			CStr Error = "Environment '{}' stopped before the launch"_f << _pEnvironment->m_Name;
			mp_pThis->fp_OnLaunchFailed(_pApplication, Error);

			co_return DMibErrorInstance(Error);
		}

		_pApplication->m_bDistributedStartupFinished = false;

		// Record the environment before calling the agent because a ticket request can arrive before the launch reply.
		_pApplication->m_pLaunchedEnvironment = _pEnvironment;
		_pApplication->m_bStopConfirmed = false;

		// The agent can report an error of the application before the launch reply arrives
		_pApplication->m_bEnvironmentLaunchFailed = false;

		auto LaunchResult = co_await _pEnvironment->f_EndWithAgent<CStr>
			(
				[&]
				{
					return _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_LaunchApplication)
						(fg_Move(Launch))
						.f_Timeout(60.0 * 60.0, "Timed out launching application in environment (1 hour)")
					;
				}
			)
			.f_Wrap()
		;

		// A stop during the launch can have been confirmed before the process existed
		_pApplication->m_bStopConfirmed = false;

		// Only a process that a stop in progress missed needs to be stopped here
		co_await fp_WaitForPendingAppStop(_pApplication);

		if (_pApplication->m_bDeleted)
		{
			// A stop by name could reach a replacement launched in the same environment. Leave that process alone.
			auto *pCurrent = mp_pThis->mp_Applications.f_FindEqual(_pApplication->m_Name);
			if (_pEnvironment->m_AgentInterface && (!pCurrent || (*pCurrent)->m_pLaunchedEnvironment != _pEnvironment))
				co_await f_StopLateEnvironmentLaunch(_pApplication->m_Name, _pEnvironment, "Failed to stop application launched after its removal");

			co_return DMibErrorInstance("Application deleted");
		}

		if (!LaunchResult && fp_LeaveLaunchToStop(*_pApplication))
		{
			// The agent tries a failed launch again when the stop reached it before it knew the application
			if (_pEnvironment->m_AgentInterface && _pApplication->m_pLaunchedEnvironment != _pEnvironment)
				co_await f_StopLateEnvironmentLaunch(_pApplication->m_Name, _pEnvironment, "Failed to stop application whose launch failed after its stop");

			co_return DMibErrorInstance("Application was stopped while launching in environment '{}'"_f << _pEnvironment->m_Name);
		}

		if (!LaunchResult)
		{
			CStr Error = fg_AppManager_SanitizeGuestError(LaunchResult.f_GetExceptionStr(), 16 * 1024);
			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launch in environment '{}' failed. {}"_f << _pEnvironment->m_Name << Error, CAppManagerInterface::EStatusSeverity_Error);

			co_await fp_AbortEnvironmentLaunch(_pApplication, _pEnvironment);
			co_await fp_WaitForPendingAppStop(_pApplication);

			co_return DMibErrorInstance(Error);
		}

		// A stop can clear the association before the agent creates the process. Stop a late process if the launch reply arrives after that
		// point.
		if (_pApplication->m_pLaunchedEnvironment != _pEnvironment)
		{
			if (_pEnvironment->m_AgentInterface && !_pApplication->m_bDeleted)
				co_await f_StopLateEnvironmentLaunch(_pApplication->m_Name, _pEnvironment, "Failed to stop application launched after its stop");

			co_return DMibErrorInstance("Application was stopped while launching in environment '{}'"_f << _pEnvironment->m_Name);
		}

		if (fp_LeaveLaunchToStop(*_pApplication))
			co_return DMibErrorInstance("Application was stopped while launching in environment '{}'"_f << _pEnvironment->m_Name);

		// Adopt a process using its current launch ID so its registration remains valid.
		_pApplication->m_LaunchID = fg_Move(*LaunchResult);

		// A new process can register before the launch returns. Discard only the older registration and retain the one that belongs to this
		// launch.
		if (_pApplication->m_LaunchID == NewLaunchID && _pApplication->m_AppInterfaceAssignSequence == AppInterfaceAssignSequence)
			mp_pThis->fp_DiscardPreviousAppInterface(*_pApplication);

		_pApplication->m_bLaunched = true;
		_pApplication->m_bStopIncomplete = false;

		if (!_pApplication->m_Settings.m_bDistributedApp)
		{
			// The end of the launch clears an interface that isn't marked as started, but an application can register without being waited for
			_pApplication->m_bDistributedStartupFinished = !!_pApplication->m_AppInterface;
			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);

			co_return CAppLaunchResult{};
		}

		co_return co_await fp_WaitForEnvironmentLaunchedApplication(_pApplication, _pEnvironment, fg_Move(_pState));
	}

	CExceptionPointer CAppManagerActor::CEnvironmentManager::fp_CheckNotStoppedManually(TCSharedPointer<CApplication> const &_pApplication, CEnvironment const &_Environment)
	{
		if (!_Environment.m_bStoppedManually)
			return nullptr;

		CStr Status = "Environment '{}' was stopped. Start it with --environment-start."_f << _Environment.m_Name;
		mp_pThis->fp_AppLaunchStateChanged(_pApplication, Status, CAppManagerInterface::EStatusSeverity_Warning);

		return DMibErrorInstance(Status);
	}

	auto CAppManagerActor::CEnvironmentManager::fp_PrepareEnvironmentLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment)
		-> TCFuture<CEnvironmentLaunchPreparation>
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

		auto EnsureResult = co_await f_EnsureEnvironmentStarted(_pEnvironment).f_Wrap();

		if (!EnsureResult)
		{
			if (auto pException = fp_CheckNotStoppedManually(_pApplication, *_pEnvironment))
				co_return pException;

			mp_pThis->fp_OnLaunchFailed(_pApplication, "Failed to start environment '{}': {}"_f << _pEnvironment->m_Name << EnsureResult.f_GetExceptionStr());

			co_return EnsureResult.f_GetException();
		}

		CEnvironmentLaunchPreparation Preparation;
		Preparation.m_LowPortExecutables = co_await fp_FindLowPortExecutablesToLaunch(_pApplication, _pEnvironment);

		auto InterfaceAddress = co_await f_EnsureEnvironmentListen(_pEnvironment).f_Wrap();

		if (!InterfaceAddress)
		{
			mp_pThis->fp_OnLaunchFailed(_pApplication, "Failed to ensure listen for environment '{}': {}"_f << _pEnvironment->m_Name << InterfaceAddress.f_GetExceptionStr());

			co_return InterfaceAddress.f_GetException();
		}

		Preparation.m_InterfaceAddress = fg_Move(*InterfaceAddress);

		co_return fg_Move(Preparation);
	}

	// For a Local agent, select pending grants by checking digests before sending the executable names. For a container or VM agent,
	// pass every declared low-port executable because ownership changes at launch can clear capabilities.
	auto CAppManagerActor::CEnvironmentManager::fp_FindLowPortExecutablesToLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment)
		-> TCFuture<TCVector<CStr>>
	{
		TCVector<CStr> LowPortExecutables;

		if (!_pEnvironment->m_Settings.f_Traits().m_bRunsInGuest)
		{
#ifdef DPlatformFamily_Linux
			if (!_pApplication->m_LowPortExecutablesToGrant.f_IsEmpty())
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				auto InstalledResult = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [Directory = _pApplication->f_GetDirectory(), ToGrant = _pApplication->m_LowPortExecutablesToGrant]()
						{
							return fsp_FindInstalledLowPortExecutables(Directory, ToGrant);
						}
					)
					.f_Wrap()
				;

				if (InstalledResult)
					LowPortExecutables = fg_Move(*InstalledResult);
				else
					fg_Move(InstalledResult) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to read the low-port executables");
			}
#endif
		}
		else if (auto pLowPortExecutables = _pApplication->m_LastInstalledVersionInfo.m_ExtraInfo.f_GetMember("LowPortExecutables", EJsonType_Array))
		{
			for (auto &Executable : pLowPortExecutables->f_Array())
			{
				if (Executable.f_IsString())
					LowPortExecutables.f_Insert(Executable.f_String());
			}
		}

		co_return fg_Move(LowPortExecutables);
	}

#ifdef DPlatformFamily_Linux
	TCVector<CStr> CAppManagerActor::CEnvironmentManager::fsp_FindInstalledLowPortExecutables(CStr const &_Directory, TCMap<CStr, CStr> const &_ToGrant)
	{
		TCVector<CStr> Installed;
		for (auto &Digest : _ToGrant)
		{
			auto &Executable = _ToGrant.fs_GetKey(Digest);
			try
			{
				if (!fg_AppManager_InstalledLowPortExecutablePath(_Directory, Executable, Digest).f_IsEmpty())
					Installed.f_Insert(Executable);
			}
			catch (CException const &_Exception)
			{
				[[maybe_unused]] auto &Exception = _Exception;
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the low port executable '{}': {}", _Directory / Executable, Exception);
			}
		}

		return Installed;
	}
#endif

	auto CAppManagerActor::CEnvironmentManager::fp_MakeEnvironmentLaunch(CApplication &_Application, CEnvironment const &_Environment, CEnvironmentLaunchPreparation &&_Preparation)
		-> CAppManagerEnvironmentInterface::CEnvironmentLaunch
	{
		CAppManagerEnvironmentInterface::CEnvironmentLaunch Launch;
		Launch.m_Name = _Application.m_Name;

		if (!fp_EnvironmentUsesRemoteStorage(_Environment))
			Launch.m_Directory = _Application.f_GetDirectory();
		Launch.m_Executable = _Application.m_Settings.m_Executable;
		Launch.m_Parameters = _Application.m_Settings.m_ExecutableParameters;
		Launch.m_RunAsUser = _Application.m_Settings.m_RunAsUser;
		Launch.m_RunAsGroup = _Application.m_Settings.m_RunAsGroup;
		Launch.m_bRunAsUserHasShell = _Application.m_Settings.m_bRunAsUserHasShell;
#ifdef DPlatformFamily_Windows
		Launch.m_RunAsUserPassword = _Application.m_Settings.m_RunAsUserPassword;
#endif
		Launch.m_bDistributedApp = _Application.m_Settings.m_bDistributedApp;
		Launch.m_InterfaceAddress = _Preparation.m_InterfaceAddress.f_Encode();
		Launch.m_LaunchID = _Application.m_LaunchID;
		// Staging can create application accounts before installing that application's OS dependencies. Account tools must already be
		// present in the environment.
		Launch.m_OSDependencies = _Application.m_Settings.m_OSDependencies;
		Launch.m_LowPortExecutables = fg_Move(_Preparation.m_LowPortExecutables);

		return Launch;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_StopLateEnvironmentLaunch(CStr _Name, TCSharedPointer<CEnvironment> _pEnvironment, CStr _ErrorDescription)
	{
		co_await _pEnvironment->f_EndWithAgent<uint32>
			(
				[&]
				{
					return _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
						(_Name)
						.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
					;
				}
			)
			.f_Wrap()
			> fg_LogError("Malterlib/Cloud/AppManager", _ErrorDescription)
		;

		co_return {};
	}

	// A launch ends only after a stop in progress. Until then the application can still run its pre-stop hook, which a second stop would
	// interrupt and the error script of a failed update could disturb.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_WaitForPendingAppStop(TCSharedPointer<CApplication> _pApplication)
	{
		while (_pApplication->m_bPendingStop && !_pApplication->m_bDeleted)
			co_await _pApplication->m_OnLaunchStopWaitEnd.f_Insert().f_Future();

		co_return {};
	}

	// Returns whether the application was stopped, so that the stop decides its status and stops its process. The end of the launch would
	// clear the registered interface unless the startup counts as finished, but the stop needs the interface for the pre-stop hook.
	bool CAppManagerActor::CEnvironmentManager::fp_LeaveLaunchToStop(CApplication &_Application)
	{
		if (!_Application.m_bStopped)
			return false;

		if (_Application.m_bPendingStop)
			_Application.m_bDistributedStartupFinished = true;

		return true;
	}

	// Hold the last launch-state reference while waiting for registration and startup. Cleanup must finish before the caller can retry.
	auto CAppManagerActor::CEnvironmentManager::fp_WaitForEnvironmentLaunchedApplication
		(
			TCSharedPointer<CApplication> _pApplication
			, TCSharedPointer<CEnvironment> _pEnvironment
			, TCSharedPointer<CLaunchState> _pState
		)
		-> TCFuture<CAppLaunchResult>
	{
		// As for a process launched on the host, an exit or the loss of the environment fails the launch, while an error that the application
		// returns is part of its result
		auto fFailLaunch = [&](CStr _Error) -> TCUnsafeFuture<CAppLaunchResult>
			{
				if (mp_pThis->mp_Shutdown.f_IsShuttingDown())
					co_return {_Error};

				co_await fp_AbortEnvironmentLaunch(_pApplication, _pEnvironment);
				co_await fp_WaitForPendingAppStop(_pApplication);

				if (_pApplication->m_bEnvironmentLaunchFailed)
					co_return DMibErrorInstance(_Error);

				co_return {_Error};
			}
		;

		if (!_pApplication->m_AppInterface && !_pApplication->m_bEnvironmentLaunchFailed)
		{
			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for distributed app register)", CAppManagerInterface::EStatusSeverity_Warning);

			auto RegisterResult = co_await mp_pThis->fp_WaitForApplicationRegistration(*_pApplication)
				.f_Timeout(60.0 * 60.0, "Timed out waiting for application to register (1 hour)")
				.f_Wrap()
			;

			co_await fp_WaitForPendingAppStop(_pApplication);

			if (_pApplication->m_bDeleted)
				co_return {CStr("The application was removed while it started")};

			if (fp_LeaveLaunchToStop(*_pApplication))
				co_return {CStr("The application was stopped while it started")};

			if (!RegisterResult)
			{
				CStr Error = RegisterResult.f_GetExceptionStr();
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to register: {}", _pApplication->m_Name, Error);

				mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (app register failed: '{}')"_f << Error, CAppManagerInterface::EStatusSeverity_Error);

				co_return co_await fFailLaunch(Error);
			}
		}

		TCAsyncResult<void> StartResult;
		if (_pApplication->m_bEnvironmentLaunchFailed)
			StartResult.f_SetException(DMibErrorInstance(_pApplication->m_LaunchStatus));
		else
		{
			if (!_pApplication->m_AppInterface)
			{
				_pApplication->m_bEnvironmentLaunchFailed = true;
				co_return co_await fFailLaunch("The application disconnected while it started");
			}

			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);

			// The startup result can stay out for long after the process or its environment ended, so
			// fp_AbortPendingDistributedAppWaits ends the wait as well
			TCSharedPointer<TCPromise<void>> pStartupEnd = fg_Construct();
			auto StartupEnd = pStartupEnd->f_Future();
			_pApplication->m_pEnvironmentStartupEnd = pStartupEnd;

			mp_pThis->fp_WaitForApplicationStartResult(_pApplication) > [pStartupEnd](TCAsyncResult<void> &&_Result)
				{
					if (!pStartupEnd->f_IsSet())
						pStartupEnd->f_SetResult(fg_Move(_Result));
				}
			;

			StartResult = co_await fg_Move(StartupEnd).f_Wrap();
			_pApplication->m_pEnvironmentStartupEnd = nullptr;

			co_await fp_WaitForPendingAppStop(_pApplication);
		}

		if (_pApplication->m_bDeleted)
			co_return {CStr("The application was removed while it started")};

		if (_pApplication->m_bLaunching)
			_pApplication->m_bDistributedStartupFinished = true;

		if (fp_LeaveLaunchToStop(*_pApplication))
			co_return {CStr("The application was stopped while it started")};

		if (!StartResult || _pApplication->m_bEnvironmentLaunchFailed)
		{
			CStr Error = StartResult ? _pApplication->m_LaunchStatus : fg_AppManager_SanitizeGuestError(StartResult.f_GetExceptionStr(), 16 * 1024);
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to start up: {}", _pApplication->m_Name, Error);

			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << Error, CAppManagerInterface::EStatusSeverity_Error);

			co_return co_await fFailLaunch(Error);
		}

		for (auto &OnStartedDistributedApp : _pApplication->m_OnStartedDistributedApp)
			OnStartedDistributedApp.f_SetResult();

		_pApplication->m_OnStartedDistributedApp.f_Clear();

		mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);

		co_return CAppLaunchResult{};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_AbortEnvironmentLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment)
	{
		// A retry with matching launch settings can adopt the unconfirmed process. Try to stop it so the retry starts fresh.
		if (_pEnvironment->m_AgentInterface && !_pApplication->m_bDeleted)
		{
			auto StopResult = co_await _pEnvironment->f_EndWithAgent<uint32>
				(
					[&]
					{
						return _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
							(_pApplication->m_Name)
							.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
						;
					}
				)
				.f_Wrap()
			;

			// Keep the environment association if the stop fails so a later stop can still reach the process through the agent.
			if (!StopResult)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Error
						, "Failed to stop application '{}' after failed environment launch: {}"
						, _pApplication->m_Name
						, StopResult.f_GetExceptionStr()
					)
				;

				co_return {};
			}
		}

		if (_pApplication->m_pLaunchedEnvironment == _pEnvironment)
			_pApplication->f_ClearEnvironmentLaunch();

		_pApplication->m_bLaunched = false;

		if (!_pApplication->m_bStopped && !_pApplication->m_bDeleted)
			mp_pThis->fp_ScheduleRelaunchApp(_pApplication);

		co_return {};
	}
}
