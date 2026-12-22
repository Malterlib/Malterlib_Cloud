// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/DistributedAppInProcess>
#include <Mib/Concurrency/DistributedAppInterfaceLaunch>
#include <Mib/Cryptography/RandomID>

#include "Malterlib_Cloud_App_AppManager.h"

namespace
{
	struct CInProcessRegistry
	{
		TCFunction<TCActor<CDistributedAppActor> ()> f_GetFactory(CStr const &_ExecutablePath);

		CMutual m_Lock;
		TCMap<CStr, TCFunction<TCActor<CDistributedAppActor> ()>> m_Factories;
	};

	TCFunction<TCActor<CDistributedAppActor> ()> CInProcessRegistry::f_GetFactory(CStr const &_ExecutablePath)
	{
		DMibLock(m_Lock);

		if (auto pFactory = m_Factories.f_FindEqual(_ExecutablePath))
			return *pFactory;

		return nullptr;
	}

	TCAggregate<CInProcessRegistry> g_InProcessRegistry = {DAggregateInit};
}

namespace NMib::NCloud
{
	COnScopeExitShared fg_AppManager_RegisterInProcessFactory(CStr const &_ExecutablePath, TCFunction<TCActor<CDistributedAppActor> ()> &&_fDistributedAppFactory)
	{
		auto &Registry = *g_InProcessRegistry;

		DMibLock(Registry.m_Lock);
		Registry.m_Factories[_ExecutablePath] = fg_Move(_fDistributedAppFactory);

		return g_OnScopeExitShared / [_ExecutablePath]
			{
				auto &Registry = *g_InProcessRegistry;

				DMibLock(Registry.m_Lock);
				Registry.m_Factories.f_Remove(_ExecutablePath);
			}
		;
	}
}

namespace NMib::NCloud::NAppManager
{
	// Look up the in-process factory using the configured executable path joined to the application directory as supplied.
	auto CAppManagerActor::fp_LaunchInProcess(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CLaunchState> _pState) -> TCFuture<CAppLaunchResult>
	{
		auto &Application = *_pApplication;
		CStr ApplicationDirectory = Application.f_GetDirectory();

		auto fFactory = (*g_InProcessRegistry).f_GetFactory(ApplicationDirectory / Application.m_Settings.m_Executable);

		if (!fFactory)
		{
			CStr Error = "Could not find app in the in process registry for path: {}"_f << ApplicationDirectory / Application.m_Settings.m_Executable;
			fp_OnLaunchFailed(_pApplication, Error);

			co_return DMibErrorInstance(Error);
		}

		Application.m_ProcessLaunch = fg_ConstructActor<CDistributedAppInProcessActor>
			(
				mp_State.m_LocalAddress
				, mp_State.m_TrustManager
				, g_ActorFunctor / [_pApplication, this](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _Certificate) -> TCFuture<void>
				{
					co_return co_await fp_OnApplicationTicketGranted(_pApplication, _HostID);
				}
				, Application.m_Name
				, false
			)
		;

		auto &InProcessLaunch = Application.m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>();
		if (mp_Shutdown.f_IsShuttingDown())
			mp_Shutdown.f_SetInProcessDestroyDeadline(InProcessLaunch);

		TCPromiseFuturePair<CStr> Launch;
		InProcessLaunch(&CDistributedAppInProcessActor::f_Launch, ApplicationDirectory, fg_Move(fFactory), fg_TempCopy(Application.m_Settings.m_ExecutableParameters))
			> fg_Move(Launch.m_Promise)
		;
		auto Launched = co_await mp_Shutdown.f_EndAtShutdown(fg_Move(Launch.m_Future)).f_Wrap();

		if (!Launched)
		{
			fp_AppLaunchStateChanged(_pApplication, fg_Format("Failed launch: {}", Launched.f_GetExceptionStr()), CAppManagerInterface::EStatusSeverity_Error);

			// Preserve a registered application's interface so shutdown can call its pre-stop hook even while startup is pending.
			if (mp_State.m_bStoppingApp)
			{
				if (_pApplication->m_AppInterface)
					_pApplication->m_bDistributedStartupFinished = true;
			}
			else if (!_pApplication->m_bStopped)
				fp_ScheduleRelaunchApp(_pApplication);

			co_return Launched.f_GetException();
		}

		if (_pApplication->m_bDeleted)
			co_return DMibErrorInstance("Application deleted");

		if (!_pApplication->m_AppInterface)
		{
			auto Result = co_await fp_WaitForApplicationRegistration(*_pApplication).f_Timeout(60.0 * 60.0, "Timed out waiting for application to register (1 hour)").f_Wrap();

			if (_pApplication->m_bDeleted)
				co_return {};

			if (!Result)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to register: {}", _pApplication->m_Name, Result.f_GetExceptionStr());
				fp_AppLaunchStateChanged(_pApplication, "Launched (app register failed: '{}')"_f << Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

				co_return {Result.f_GetExceptionStr()};
			}
		}

		if (!_pApplication->m_AppInterface)
			co_return DMibErrorInstance("Internal error: No app interface");

		fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);

		auto StartResult = co_await fp_WaitForApplicationStartResult(_pApplication).f_Wrap();

		if (_pApplication->m_bDeleted)
			co_return {};

		if (CStr Error = fp_OnDistributedStartupFinished(_pApplication, _pState, StartResult); !Error.f_IsEmpty())
			co_return {Error};

		co_return {};
	}

	auto CAppManagerActor::fp_LaunchProcess(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CLaunchState> _pState) -> TCFuture<CAppLaunchResult>
	{
		auto &Application = *_pApplication;

		TCPromiseFuturePair<CAppLaunchResult> Launched;
		TCSharedPointer<CProcessLaunchState> pProcessState = fg_Construct();
		pProcessState->m_pLaunch = _pState;
		pProcessState->m_Launched = fg_Move(Launched.m_Promise);

		CProcessLaunchActor::CLaunch Launch = fp_MakeProcessLaunch(_pApplication, pProcessState);

		Application.m_LaunchID = fg_RandomID();

		auto fOnLaunchError = g_ActorFunctor / [this, _pApplication, pState = fg_Move(pProcessState)](NStr::CStr _Error) -> TCFuture<void>
			{
				fp_OnLaunchError(_pApplication, pState, _Error);

				co_return {};
			}
		;

		if (!Application.m_EnvironmentHostAddress.f_IsEmpty())
		{
			// The agent returns when the process starts. For distributed applications, the host waits separately for registration and startup.
			NWeb::NHTTP::CUrl HostAddress;
			if (!HostAddress.f_Decode(Application.m_EnvironmentHostAddress))
				co_return DMibErrorInstance("Invalid environment host interface address '{}'"_f << Application.m_EnvironmentHostAddress);

			Application.m_ProcessLaunch = fg_ConstructActor<CDistributedAppInterfaceLaunchActor>
				(
					HostAddress
					, g_ActorFunctor / [this, LaunchID = Application.m_EnvironmentHostLaunchID]() -> TCFuture<CStr>
					{
						co_return co_await mp_pEnvironmentAgent->f_RequestApplicationConnectionTicket(LaunchID);
					}
					, fg_Move(fOnLaunchError)
					, Application.m_Name
					, Application.m_EnvironmentHostLaunchID
				)
			;
		}
		else
		{
			Application.m_ProcessLaunch = fg_ConstructActor<CDistributedAppInterfaceLaunchActor>
				(
					mp_State.m_LocalAddress
					, mp_State.m_TrustManager
					, g_ActorFunctor / [_pApplication, this](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _Certificate) -> TCFuture<void>
					{
						co_return co_await fp_OnApplicationTicketGranted(_pApplication, _HostID);
					}
					, fg_Move(fOnLaunchError)
					, Application.m_Name
					, Application.m_LaunchID
					, false
				)
			;
		}

		auto LaunchSubscription = co_await Application.m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>()
			(&CProcessLaunchActor::f_Launch, fg_Move(Launch), fg_ThisActor(this))
			.f_Wrap()
		;

		if (_pApplication->m_bDeleted)
			co_return DMibErrorInstance("Application deleted");

		if (!LaunchSubscription)
		{
			_pState->m_Cleanup.f_Clear();
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to launch app '{}': {}", _pApplication->m_Name, LaunchSubscription.f_GetExceptionStr());
			fp_ScheduleRelaunchApp(_pApplication);
			co_return LaunchSubscription.f_GetException();
		}

		_pApplication->m_ProcessLaunchSubscription = fg_Move(*LaunchSubscription);

		co_return co_await fg_Move(Launched.m_Future);
	}

	auto CAppManagerActor::fp_MakeProcessLaunch(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState) -> CProcessLaunchActor::CLaunch
	{
		auto &Application = *_pApplication;
		CStr ApplicationDirectory = Application.f_GetDirectory();

		CProcessLaunchActor::CLaunch Launch = CProcessLaunchParams::fs_LaunchExecutable
			(
				ApplicationDirectory / Application.m_Settings.m_Executable
				, Application.m_Settings.m_ExecutableParameters
				, ApplicationDirectory
				, [this, _pApplication, pState = _pState](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
				{
					fp_OnProcessStateChanged(_pApplication, pState, _State);
				}
			)
		;

		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
		if (mp_bLogLaunchesToStdErr)
			Launch.m_ToLog |= CProcessLaunchActor::ELogFlag_All | CProcessLaunchActor::ELogFlag_AdditionallyOutputToStdErr;
		Launch.m_LogName = _pApplication->m_Name;

		auto &LaunchParams = Launch.m_Params;

		LaunchParams.m_fOnOutput = [_pApplication](EProcessLaunchOutputType _OutputType, NMib::NStr::CStr const &_Output)
			{
				if (_Output.f_IsEmpty())
					return;
				if (_OutputType == EProcessLaunchOutputType_StdErr)
					_pApplication->m_LastStdErr = _Output.f_TrimRight();
				else if (_OutputType != EProcessLaunchOutputType_StdOut)
					_pApplication->m_LastError = _Output.f_TrimRight();
			}
		;

		LaunchParams.m_RunAsUser = fp_GetRunAsUser(Application.m_Settings);
#ifdef DPlatformFamily_Windows
		LaunchParams.m_RunAsUserPassword = Application.m_Settings.m_RunAsUserPassword;
#endif
		LaunchParams.m_RunAsGroup = fp_GetRunAsGroup(Application.m_Settings);
		LaunchParams.m_Environment["HOME"] = ApplicationDirectory + "/.home";
		LaunchParams.m_Environment["TMPDIR"] = ApplicationDirectory + "/.tmp";
#ifdef DPlatformFamily_Windows
		LaunchParams.m_Environment["TMP"] = ApplicationDirectory + "/.tmp";
		LaunchParams.m_Environment["TEMP"] = ApplicationDirectory + "/.tmp";
#endif
		LaunchParams.m_bMergeEnvironment = true;
		LaunchParams.m_bCreateNewProcessGroup = true;
		LaunchParams.m_bShowLaunched = false;

		return Launch;
	}

	void CAppManagerActor::fp_OnProcessStateChanged
		(
			TCSharedPointer<CApplication> const &_pApplication
			, TCSharedPointer<CProcessLaunchState> const &_pState
			, CProcessLaunchStateChangeVariant const &_State
		)
	{
		if (_pApplication->m_bDeleted)
			return;

		switch (_State.f_GetTypeID())
		{
		case NProcess::EProcessLaunchState_Launched: fp_OnProcessLaunched(_pApplication, _pState); break;
		case NProcess::EProcessLaunchState_LaunchFailed:
			{
				auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();
				if (!_pApplication->m_bStopped)
					fp_ScheduleRelaunchApp(_pApplication);

				fp_AppLaunchStateChanged(_pApplication, fg_Format("Failed launch: {}", LaunchError), CAppManagerInterface::EStatusSeverity_Error);
				_pState->m_pLaunch->m_Cleanup.f_Clear();
				if (!_pState->m_Launched.f_IsSet())
					_pState->m_Launched.f_SetException(DMibErrorInstance(LaunchError));
			}
			break;
		case NProcess::EProcessLaunchState_Exited: fp_OnProcessExited(_pApplication, _pState, _State.f_Get<NProcess::EProcessLaunchState_Exited>()); break;
		}
	}

	void CAppManagerActor::fp_OnProcessLaunched(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState)
	{
		// Wait here only for distributed applications that register directly with this AppManager.
		if (_pApplication->m_Settings.m_bDistributedApp && _pApplication->m_EnvironmentHostAddress.f_IsEmpty())
		{
			fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for distributed app register)", CAppManagerInterface::EStatusSeverity_Warning);

			TCPromiseFuturePair<void> RegisterPromise;

			if (_pApplication->m_AppInterface)
				RegisterPromise.m_Promise.f_SetResult();
			else
				fp_WaitForApplicationRegistration(*_pApplication).f_Timeout(60.0 * 60.0, "Timed out waiting for application to register (1 hour)") > fg_Move(RegisterPromise.m_Promise);

			fg_Move(RegisterPromise.m_Future) > [this, _pApplication, pState = _pState](TCAsyncResult<void> &&_Result)
				{
					fp_OnApplicationRegistered(_pApplication, pState, _Result);
				}
			;
			return;
		}
		_pState->m_pLaunch->m_Cleanup.f_Clear();
		fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);
		if (!_pState->m_Launched.f_IsSet())
			_pState->m_Launched.f_SetResult(CAppLaunchResult{});
	}

	void CAppManagerActor::fp_OnApplicationRegistered
		(
			TCSharedPointer<CApplication> const &_pApplication
			, TCSharedPointer<CProcessLaunchState> const &_pState
			, TCAsyncResult<void> const &_Result
		)
	{
		if (_pApplication->m_bDeleted)
			return;

		if (!_Result)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to register: {}", _pApplication->m_Name, _Result.f_GetExceptionStr());
			fp_AppLaunchStateChanged(_pApplication, "Launched (app register failed: '{}')"_f << _Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

			if (!_pState->m_Launched.f_IsSet())
				_pState->m_Launched.f_SetResult(CAppLaunchResult{_Result.f_GetExceptionStr()});
			return;
		}

		fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);
		DMibFastCheck(!!_pApplication->m_AppInterface);
		fp_WaitForApplicationStartResult(_pApplication) > [this, _pApplication, pState = _pState](TCAsyncResult<void> &&_Result)
			{
				CStr Error = fp_OnDistributedStartupFinished(_pApplication, pState->m_pLaunch, _Result);
				if (!pState->m_Launched.f_IsSet())
					pState->m_Launched.f_SetResult(CAppLaunchResult{Error});
			}
		;
	}

	auto CAppManagerActor::fp_OnDistributedStartupFinished
		(
			TCSharedPointer<CApplication> const &_pApplication
			, TCSharedPointer<CLaunchState> const &_pState
			, TCAsyncResult<void> const &_Result
		)
		-> CStr
	{
		if (_pApplication->m_bLaunching)
			_pApplication->m_bDistributedStartupFinished = true;

		_pState->m_Cleanup.f_Clear();
		if (_Result)
		{
			for (auto &OnStartedDistributedApp : _pApplication->m_OnStartedDistributedApp)
				OnStartedDistributedApp.f_SetResult();
			_pApplication->m_OnStartedDistributedApp.f_Clear();

			fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);
		}
		else
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to start up: {}", _pApplication->m_Name, _Result.f_GetExceptionStr());
			fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << _Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

			return _Result.f_GetExceptionStr();
		}

		return {};
	}

	void CAppManagerActor::fp_OnLaunchError(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState, CStr const &_Error)
	{
		if (!_pApplication->m_Settings.m_bDistributedApp || _pApplication->m_AppInterface)
			return;

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to start up before registering: {}", _pApplication->m_Name, _Error);

		fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << _Error, CAppManagerInterface::EStatusSeverity_Error);

		if (!_pState->m_Launched.f_IsSet())
			_pState->m_Launched.f_SetResult(CAppLaunchResult{_Error});

		_pState->m_pLaunch->m_Cleanup.f_Clear();
	}

	void CAppManagerActor::fp_OnProcessExited(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState, uint32 _ExitStatus)
	{
		CStr RelaunchInfo;
		if (!_pApplication->m_bStopped)
		{
			RelaunchInfo = "Waiting to retry launching. ";
			_pApplication->m_AppInterface.f_Clear();
		}

		// Treat an unrequested process exit as a failure even if its exit status is zero. The host can then release registration and
		// startup waiters.
		if (_ExitStatus)
		{
			fp_AppLaunchStateChanged
				(
					_pApplication
					, fg_Format("{}Exited with {}. {}. {}.", RelaunchInfo, _ExitStatus, _pApplication->m_LastStdErr, _pApplication->m_LastError)
					, _pApplication->m_bStopped ? CAppManagerInterface::EStatusSeverity_Warning : CAppManagerInterface::EStatusSeverity_Error
				)
			;
		}
		else
		{
			fp_AppLaunchStateChanged
				(
					_pApplication
					, fg_Format("{}Exited with {}", RelaunchInfo, _ExitStatus)
					, _pApplication->m_bStopped ? CAppManagerInterface::EStatusSeverity_Warning : CAppManagerInterface::EStatusSeverity_Error
				)
			;
		}

		if (!_pState->m_Launched.f_IsSet())
		{
			_pState->m_Launched.f_SetException
				(
					DMibErrorInstance
					(
						fg_Format
						(
							"{} exited with '{}' before fully launched:\n{}"
							, _pApplication->f_GetDirectory() / _pApplication->m_Settings.m_Executable
							, _ExitStatus
							, _pApplication->m_LastStdErr
						)
					)
				)
			;
		}

		_pState->m_pLaunch->m_Cleanup.f_Clear();

		for (auto &Promise : _pApplication->m_OnRegisterDistributedApp)
			Promise.f_SetException(DMibErrorInstance("Application exited"));

		for (auto &Promise : _pApplication->m_OnStartedDistributedApp)
			Promise.f_SetException(DMibErrorInstance("Application exited"));

		_pApplication->m_OnRegisterDistributedApp.f_Clear();
		_pApplication->m_OnStartedDistributedApp.f_Clear();

		if (!_pApplication->m_bStopped)
			fp_ScheduleRelaunchApp(_pApplication);
	}

	TCFuture<void> CAppManagerActor::fp_OnApplicationTicketGranted(TCSharedPointer<CApplication> _pApplication, CStr _HostID)
	{
		if (_pApplication->m_bDeleted)
			co_return DMibErrorInstance("Application deleted");

		if (_pApplication->m_AssociatedHostID != _HostID)
		{
			_pApplication->m_AssociatedHostID = _HostID;
			mp_pRebootPrevention->f_UpdateApplicationFlags(_pApplication->m_Name);
			fp_SendAppChange_AddedOrChanged(*_pApplication);
		}

		auto Result = co_await fp_UpdateApplicationJson(_pApplication).f_Wrap();

		if (!Result)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Failed to update application JSON when granting connection ticket for '{}': {}"
					, _pApplication->m_Name
					, Result.f_GetExceptionStr()
				)
			;
			co_return DMibErrorInstance("Failed to update application JSON, see AppManager log for details");
		}

		co_return {};
	}
}
