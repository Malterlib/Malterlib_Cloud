// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>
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
	void CAppManagerActor::fp_ScheduleRelaunchApp(TCSharedPointer<CApplication> const &_pApplication)
	{
		_pApplication->f_Clear();
		_pApplication->m_bPreventLaunch_DelayAfterFailure = true;
		fg_OneshotTimer
			(
				10.0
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

		// The process that an incomplete stop left can't be reached without a launcher or an environment association, so this launch replaces it.
		// The launch in an environment that is still associated adopts that process and clears the mark once it succeeds.
		if (!_pApplication->m_pLaunchedEnvironment)
			_pApplication->m_bStopIncomplete = false;

		_pApplication->m_bDistributedStartupFinished = false;
		struct CState
		{
			COnScopeExitShared m_Cleanup;
		};

		TCSharedPointer<CState> pState = fg_Construct();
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
				fp_AppLaunchStateChanged(_pApplication, Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
				if (!_pApplication->m_bStopped && !_pApplication->m_bDeleted)
					fp_ScheduleRelaunchApp(_pApplication);

				co_return Result.f_GetException();
			}
		}

		// The agent installs application dependencies at launch, so update scripts cannot rely on newly declared packages. The host installs
		// dependencies only for executables it launches. A self-update source describes agent dependencies and does not wait for a package
		// manager.
		if (_pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty() && !_pApplication->m_Settings.m_bSelfUpdateSource && !_pApplication->m_Settings.m_Executable.f_IsEmpty())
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

			// A dependency can stop the application while installation is suspended.
			if (_pApplication->m_bStopped)
				co_return DMibErrorInstance("Application was stopped while installing its OS dependencies");

			if (!Result)
			{
				fp_AppLaunchStateChanged(_pApplication, Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
				if (!_pApplication->m_bStopped && !_pApplication->m_bDeleted)
					fp_ScheduleRelaunchApp(_pApplication);

				co_return Result.f_GetException();
			}

#ifdef DPlatformFamily_Linux
			// Dependencies can provide setcap. Retry only for executables whose digests still match those recorded when capabilities could not
			// be set.
			if (!_pApplication->m_LowPortExecutablesToGrant.f_IsEmpty())
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				auto HandledResult = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [Directory = _pApplication->f_GetDirectory(), ToGrant = _pApplication->m_LowPortExecutablesToGrant]()
						{
							// A grant is handled when it succeeds or the executable is no longer eligible. Keep grants that fail with an
							// exception pending for retry.
							TCMap<CStr, CStr> Handled;
							for (auto &Digest : ToGrant)
							{
								auto &Executable = ToGrant.fs_GetKey(Digest);
								try
								{
									CStr ExecutablePath = fg_AppManager_InstalledLowPortExecutablePath(Directory, Executable, Digest);
									if (!ExecutablePath.f_IsEmpty())
										CProcessLaunch::fs_LaunchTool("setcap", {"cap_net_bind_service=ep", ExecutablePath});

									Handled[Executable] = Digest;
								}
								catch (CException const &_Exception)
								{
									DMibLogWithCategory
										(
											Malterlib/Cloud/AppManager
											, Warning
											, "Failed to set the capabilities of the low port executable '{}': {}"
											, Directory / Executable
											, _Exception
										)
									;
								}
							}

							return Handled;
						}
					)
					.f_Wrap()
				;

				if (!HandledResult)
					fg_Move(HandledResult) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to set the capabilities of the low port executables");
				else if (!HandledResult->f_IsEmpty())
				{
					// An install can replace the pending capability entries while this pass is suspended.
					for (auto &Digest : *HandledResult)
					{
						auto &Executable = HandledResult->fs_GetKey(Digest);
						if (auto *pCurrent = _pApplication->m_LowPortExecutablesToGrant.f_FindEqual(Executable); pCurrent && *pCurrent == Digest)
							_pApplication->m_LowPortExecutablesToGrant.f_Remove(pCurrent);
					}

					co_await fp_UpdateApplicationJson(_pApplication).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save application state");
				}

				if (_pApplication->m_bStopped)
					co_return DMibErrorInstance("Application was stopped while setting the capabilities of its low port executables");
			}
#endif
		}

		auto &Application = *_pApplication;

		if (Application.m_Settings.m_bSelfUpdateSource)
		{
			CAppLaunchResult Result;
			if (_pApplication->m_bJustUpdated)
			{
				// The self-update replaces the files of the running installation and can start a replacement AppManager, so it doesn't start
				// during shutdown or a destroy. The saved state keeps it for the next start.
				if (mp_State.m_bStoppingApp || mp_bLaunchesEndedAtShutdown)
					co_return DMibErrorInstance("The AppManager is shutting down. The self update runs when it starts again.");

				// The update attempt of a self-update that shutdown deferred (fp_UpdateApplication_DeferSelfUpdateToNextStart) is handed to the
				// replacement AppManager, which reports its result, with the same save
				auto fMoveSelfUpdateRecord = [this, Name = _pApplication->m_Name](CStr const &_From, CStr const &_To)
					{
						auto &StateData = mp_State.m_StateDatabase.m_Data;
						auto *pRecord = StateData.f_GetMember(_From, EJsonType_Object);
						if (!pRecord || pRecord->f_GetMemberValue("Name", "").f_String() != Name)
							return;

						auto Record = fg_Move(*pRecord);
						StateData.f_RemoveMember(_From);
						StateData[_To] = fg_Move(Record);
					}
				;

				// A deferred attempt belongs to the build that its update installed. An install of another build since, as of an update while the
				// source was stopped, replaced it, so the record is dropped with the save below instead of being handed to the replacement.
				auto *pDeferredRecord = mp_State.m_StateDatabase.m_Data.f_GetMember("DeferredSelfUpdateProcess", EJsonType_Object);
				if (pDeferredRecord && pDeferredRecord->f_GetMemberValue("Name", "").f_String() == _pApplication->m_Name)
				{
					CPendingSelfupdate Deferred;
					{
						auto CaptureScope = co_await (g_CaptureExceptions % "Failed to read the record of the deferred self update");
						Deferred = fsp_PendingSelfUpdateFromRecord(*pDeferredRecord);
					}

					if
					(
						Deferred.m_VersionID != _pApplication->m_LastInstalledVersion
						|| Deferred.m_VersionTime != _pApplication->m_LastInstalledVersionInfo.m_Time
						|| Deferred.m_VersionRetrySequence != _pApplication->m_LastInstalledVersionInfo.m_RetrySequence
					)
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Warning
								, "Dropping the deferred self update of '{}' to {}, since {} was installed after it"
								, _pApplication->m_Name
								, Deferred.m_VersionID
								, _pApplication->m_LastInstalledVersion
							)
						;
						mp_State.m_StateDatabase.m_Data.f_RemoveMember("DeferredSelfUpdateProcess");
					}
				}

				// The self-update ends with a restart, which would run it again if the state still asked for it. A shutdown, stop or removal during
				// the save is handled below, and the copy of the files is dispatched without a suspension after that check and runs to its end, so
				// only a crash of this process leaves the handed over attempt without its files installed.
				_pApplication->m_bJustUpdated = false;
				fMoveSelfUpdateRecord("DeferredSelfUpdateProcess", "PendingSelfUpdateProcess");
				co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save the state of the self update source");

				if (_pApplication->m_bDeleted)
				{
					auto &StateData = mp_State.m_StateDatabase.m_Data;
					if (auto *pRecord = StateData.f_GetMember("PendingSelfUpdateProcess", EJsonType_Object))
					{
						if (pRecord->f_GetMemberValue("Name", "").f_String() == _pApplication->m_Name)
						{
							StateData.f_RemoveMember("PendingSelfUpdateProcess");
							co_await (fp_SaveStateDatabase() % "Failed to remove the record of the self update of the removed source");
						}
					}

					co_return DMibErrorInstance("The self update source was removed before its self update ran");
				}

				if (mp_State.m_bStoppingApp || mp_bLaunchesEndedAtShutdown || _pApplication->m_bStopped)
				{
					_pApplication->m_bJustUpdated = true;
					fMoveSelfUpdateRecord("PendingSelfUpdateProcess", "DeferredSelfUpdateProcess");
					co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save the state of the self update source");
					if (mp_State.m_bStoppingApp || mp_bLaunchesEndedAtShutdown)
						co_return DMibErrorInstance("The AppManager is shutting down. The self update runs when it starts again.");

					co_return DMibErrorInstance("The self update source was stopped. The self update runs when it is started again.");
				}

				fp_AppLaunchStateChanged(_pApplication, "Self update source - running self update", CAppManagerInterface::EStatusSeverity_Warning);
				auto SelfUpdateResult = co_await fp_SelfUpdate(_pApplication).f_Wrap();
				if (!SelfUpdateResult || !*SelfUpdateResult)
				{
					// No replacement starts to report the handed over attempt, so this AppManager reports it as a replacement would, with the result
					// of its startup, which this launch fails when the self-update failed. Without changes to install, this AppManager already
					// runs the files of the update.
					if (auto *pRecord = mp_State.m_StateDatabase.m_Data.f_GetMember("PendingSelfUpdateProcess", EJsonType_Object))
					{
						CPendingSelfupdate PendingSelfUpdate;
						{
							auto CaptureScope = co_await (g_CaptureExceptions % "Failed to read the record of the deferred self update");
							PendingSelfUpdate = fsp_PendingSelfUpdateFromRecord(*pRecord);
						}

						mp_State.m_StateDatabase.m_Data.f_RemoveMember("PendingSelfUpdateProcess");

						if (mp_InitialStartupResultFuture.f_IsValid() && !mp_InitialStartupResult.f_IsSet())
							fp_StartPendingSelfUpdateReporting(PendingSelfUpdate);
						else
						{
							DMibLogWithCategory
								(
									Malterlib/Cloud/AppManager
									, Warning
									, "Not recording the result of the deferred self update of '{}', since the startup of the AppManager ended or reports another one"
									, _pApplication->m_Name
								)
							;
						}

						co_await fp_SaveStateDatabase().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to remove the record of the deferred self update");
					}
				}

				if (!SelfUpdateResult)
					co_return SelfUpdateResult.f_GetException();

				Result.m_bQuitManager = *SelfUpdateResult;
				if (Result.m_bQuitManager)
					fp_AppLaunchStateChanged(_pApplication, "Self update source - restarting self", CAppManagerInterface::EStatusSeverity_Warning);
				else
					fp_AppLaunchStateChanged(_pApplication, "Ready", CAppManagerInterface::EStatusSeverity_None);
			}
			else
				fp_AppLaunchStateChanged(_pApplication, "Ready", CAppManagerInterface::EStatusSeverity_None);

			_pApplication->m_bLaunched = true;

			co_return fg_Move(Result);
		}

		if (Application.m_Settings.m_Executable.f_IsEmpty())
		{
			fp_AppLaunchStateChanged(_pApplication, "No exe", CAppManagerInterface::EStatusSeverity_None);
			_pApplication->m_bLaunched = true;
			co_return CAppLaunchResult{};
		}

		// Shutdown stops the applications once, from a list it takes when it starts, so an application that launches after that, like one that an
		// add in progress launches, would miss both its stop and the termination of its process tree. A destroy without a shutdown terminates the
		// launchers it finds as it starts. The check directly precedes the launch.
		if (mp_State.m_bStoppingApp || mp_bLaunchesEndedAtShutdown)
			co_return DMibErrorInstance("The AppManager is shutting down");

		if (!Application.m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			auto *pFindEnvironment = mp_Environments.f_FindEqual(Application.m_Settings.m_LaunchEnvironment);
			if (!pFindEnvironment)
			{
				CStr Error = "Cannot launch: no such environment '{}'. Add it with --environment-add."_f << Application.m_Settings.m_LaunchEnvironment;
				fp_AppLaunchStateChanged(_pApplication, Error, CAppManagerInterface::EStatusSeverity_Error);

				// Delay relaunch after a missing environment so autostart cannot spin on synchronous failure. Retrying also allows an
				// environment to be added later.
				if (!_pApplication->m_bStopped && !_pApplication->m_bDeleted)
					fp_ScheduleRelaunchApp(_pApplication);

				co_return DMibErrorInstance(Error);
			}

			fp_AppLaunchStateChanged(_pApplication, "Launching in environment '{}'"_f << Application.m_Settings.m_LaunchEnvironment, CAppManagerInterface::EStatusSeverity_Warning);

			if (Application.m_Settings.m_bBackupEnabled && !Application.m_BackupClient)
				fp_ApplicationStartBackup(_pApplication);

			co_return co_await fp_LaunchAppInEnvironment(_pApplication, *pFindEnvironment);
		}

		if (Application.m_Settings.m_AppManagerVersion < mcp_CurrentAppMangerVersion)
		{
			fp_AppLaunchStateChanged(_pApplication, "Upgrading app manager version", CAppManagerInterface::EStatusSeverity_Warning);

			co_await fp_UpdateAppManagerApplicationVersion(_pApplication, Application.m_Settings.m_AppManagerVersion);

			Application.m_Settings.m_AppManagerVersion = mcp_CurrentAppMangerVersion;
			co_await fp_UpdateApplicationJson(_pApplication);
		}

		if (mp_State.m_bStoppingApp || mp_bLaunchesEndedAtShutdown)
			co_return DMibErrorInstance("The AppManager is shutting down");

		fp_AppLaunchStateChanged(_pApplication, "Launching", CAppManagerInterface::EStatusSeverity_Warning);

		if (Application.m_Settings.m_bBackupEnabled && !Application.m_BackupClient)
			fp_ApplicationStartBackup(_pApplication);

		CStr ApplicationDirectory = Application.f_GetDirectory();

		fp_DiscardPreviousAppInterface(Application);

		if (Application.m_Settings.m_bLaunchInProcess)
		{
			auto fFactory = (*g_InProcessRegistry).f_GetFactory(ApplicationDirectory / Application.m_Settings.m_Executable);

			if (!fFactory)
			{
				CStr Error = "Could not find app in the in process registry for path: {}"_f << ApplicationDirectory / Application.m_Settings.m_Executable;
				fp_AppLaunchStateChanged(_pApplication, Error, CAppManagerInterface::EStatusSeverity_Error);
				if (!_pApplication->m_bStopped && !_pApplication->m_bDeleted)
					fp_ScheduleRelaunchApp(_pApplication);

				co_return DMibErrorInstance(Error);
			}

			Application.m_ProcessLaunch = fg_ConstructActor<CDistributedAppInProcessActor>
				(
					mp_State.m_LocalAddress
					, mp_State.m_TrustManager
					, g_ActorFunctor / [_pApplication, this](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _Certificate) -> TCFuture<void>
					{
						if (_pApplication->m_bDeleted)
							co_return DMibErrorInstance("Application deleted");

						if (_pApplication->m_AssociatedHostID != _HostID)
						{
							_pApplication->m_AssociatedHostID = _HostID;
							fp_RebootPrevention_UpdateApplicationFlags(_pApplication->m_Name);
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
					, Application.m_Name
					, false
				)
			;

			if (mp_bStoppingApp)
				fp_SetInProcessDestroyDeadline(Application);

			// The launch waits for the startup of the application, which shutdown doesn't wait for. The application stop of the shutdown destroys
			// the in-process launcher.
			uint64 iShutdownWait = 0;
			auto ShutdownWait = fp_WaitForShutdownStart(iShutdownWait);
			auto EndShutdownWait = g_OnScopeExit / [this, iShutdownWait]
				{
					fp_EndShutdownStartWait(iShutdownWait);
				}
			;

			TCPromiseFuturePair<CStr> Launch;
			Application.m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>()
				(&CDistributedAppInProcessActor::f_Launch, ApplicationDirectory, fg_Move(fFactory), fg_TempCopy(Application.m_Settings.m_ExecutableParameters))
				> fg_Move(Launch.m_Promise)
			;

			auto LaunchResult = co_await fg_AnyDone(fg_Move(Launch.m_Future), fg_Move(ShutdownWait)).f_Wrap();

			EndShutdownWait.f_Clear();
			fp_EndShutdownStartWait(iShutdownWait);

			TCAsyncResult<void> Launched;
			if (!LaunchResult)
				Launched.f_SetException(LaunchResult.f_GetException());
			else if (!fg_Get<0>(*LaunchResult))
				Launched.f_SetException(DMibErrorInstance("The AppManager is shutting down"));
			else
				Launched.f_SetResult();

			if (!Launched)
			{
				fp_AppLaunchStateChanged(_pApplication, fg_Format("Failed launch: {}", Launched.f_GetExceptionStr()), CAppManagerInterface::EStatusSeverity_Error);

				// The application stop of the shutdown runs the pre-stop hook of an application that registered while its startup still runs,
				// through the launcher and the registered interface, which a relaunch or the launch cleanup would clear
				if (mp_bStoppingApp || mp_State.m_bStoppingApp)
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

			if (_pApplication->m_bLaunching)
				_pApplication->m_bDistributedStartupFinished = true;

			pState->m_Cleanup.f_Clear();
			if (StartResult)
			{
				for (auto &OnStartedDistributedApp : _pApplication->m_OnStartedDistributedApp)
					OnStartedDistributedApp.f_SetResult();
				_pApplication->m_OnStartedDistributedApp.f_Clear();

				fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);
			}
			else
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to start up: {}", _pApplication->m_Name, StartResult.f_GetExceptionStr());
				fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << StartResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

				co_return {StartResult.f_GetExceptionStr()};
			}

			co_return {};
		}
		else
		{
			TCPromiseFuturePair<CAppLaunchResult> LaunchPromise;
			CProcessLaunchActor::CLaunch Launch = CProcessLaunchParams::fs_LaunchExecutable
				(
					ApplicationDirectory / Application.m_Settings.m_Executable
					, Application.m_Settings.m_ExecutableParameters
					, ApplicationDirectory
					, [this, _pApplication, pState, LaunchPromise = LaunchPromise.m_Promise, ApplicationDirectory](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
					{
						if (_pApplication->m_bDeleted)
							return;

						switch (_State.f_GetTypeID())
						{
						case NProcess::EProcessLaunchState_Launched:
							{
								// The application registers with the environment host, so the agent finishes startup as soon as the process is
								// running.
								if (_pApplication->m_Settings.m_bDistributedApp && _pApplication->m_EnvironmentHostAddress.f_IsEmpty())
								{
									fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for distributed app register)", CAppManagerInterface::EStatusSeverity_Warning);

									TCPromiseFuturePair<void> RegisterPromise;

									if (_pApplication->m_AppInterface)
										RegisterPromise.m_Promise.f_SetResult();
									else
									{
										fp_WaitForApplicationRegistration(*_pApplication).f_Timeout(60.0 * 60.0, "Timed out waiting for application to register (1 hour)")
											> fg_Move(RegisterPromise.m_Promise)
										;
									}

									fg_Move(RegisterPromise.m_Future) > [this, pState, LaunchPromise, _pApplication](TCAsyncResult<void> &&_Result)
										{
											if (_pApplication->m_bDeleted)
												return;

											if (!_Result)
											{
												DMibLogWithCategory
													(
														Malterlib/Cloud/AppManager
														, Error
														, "Launched app '{}' failed to register: {}"
														, _pApplication->m_Name
														, _Result.f_GetExceptionStr()
													)
												;
												fp_AppLaunchStateChanged
													(
														_pApplication
														, "Launched (app register failed: '{}')"_f << _Result.f_GetExceptionStr()
														, CAppManagerInterface::EStatusSeverity_Error
													)
												;

												if (!LaunchPromise.f_IsSet())
													LaunchPromise.f_SetResult(CAppLaunchResult{_Result.f_GetExceptionStr()});
												return;
											}

											fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);
											DMibFastCheck(!!_pApplication->m_AppInterface);
											fp_WaitForApplicationStartResult(_pApplication) > [this, pState, LaunchPromise, _pApplication](TCAsyncResult<void> &&_Result)
												{
													if (_pApplication->m_bLaunching)
														_pApplication->m_bDistributedStartupFinished = true;

													pState->m_Cleanup.f_Clear();
													if (_Result)
													{
														for (auto &OnStartedDistributedApp : _pApplication->m_OnStartedDistributedApp)
															OnStartedDistributedApp.f_SetResult();
														_pApplication->m_OnStartedDistributedApp.f_Clear();

														fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);
														if (!LaunchPromise.f_IsSet())
															LaunchPromise.f_SetResult(CAppLaunchResult{});
													}
													else
													{
														DMibLogWithCategory
															(
																Malterlib/Cloud/AppManager
																, Error
																, "Launched app '{}' failed to start up: {}"
																, _pApplication->m_Name
																, _Result.f_GetExceptionStr()
															)
														;
														fp_AppLaunchStateChanged
															(
																_pApplication
																, "Launched (app startup failed: '{}')"_f << _Result.f_GetExceptionStr()
																, CAppManagerInterface::EStatusSeverity_Error
															)
														;

														if (!LaunchPromise.f_IsSet())
															LaunchPromise.f_SetResult(CAppLaunchResult{_Result.f_GetExceptionStr()});
													}
												}
											;
										}
									;
									return;
								}
								pState->m_Cleanup.f_Clear();
								fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);
								if (!LaunchPromise.f_IsSet())
									LaunchPromise.f_SetResult(CAppLaunchResult{});
							}
							break;
						case NProcess::EProcessLaunchState_LaunchFailed:
							{
								auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();
								if (!_pApplication->m_bStopped)
									fp_ScheduleRelaunchApp(_pApplication);

								fp_AppLaunchStateChanged(_pApplication, fg_Format("Failed launch: {}", LaunchError), CAppManagerInterface::EStatusSeverity_Error);
								pState->m_Cleanup.f_Clear();
								if (!LaunchPromise.f_IsSet())
									LaunchPromise.f_SetException(DMibErrorInstance(LaunchError));
							}
							break;
						case NProcess::EProcessLaunchState_Exited:
							{
								auto ExitStatus = _State.f_Get<NProcess::EProcessLaunchState_Exited>();

								CStr RelaunchInfo;
								if (!_pApplication->m_bStopped)
								{
									RelaunchInfo = "Waiting to retry launching. ";
									_pApplication->m_AppInterface.f_Clear();
								}

								// Any unrequested exit is an error, even with status zero. The host uses the error to fail startup waits
								// regardless of registration.
								if (ExitStatus)
								{
									fp_AppLaunchStateChanged
										(
											_pApplication
											, fg_Format("{}Exited with {}. {}. {}.", RelaunchInfo, ExitStatus, _pApplication->m_LastStdErr, _pApplication->m_LastError)
											, _pApplication->m_bStopped ? CAppManagerInterface::EStatusSeverity_Warning : CAppManagerInterface::EStatusSeverity_Error
										)
									;
								}
								else
								{
									fp_AppLaunchStateChanged
										(
											_pApplication
											, fg_Format("{}Exited with {}", RelaunchInfo, ExitStatus)
											, _pApplication->m_bStopped ? CAppManagerInterface::EStatusSeverity_Warning : CAppManagerInterface::EStatusSeverity_Error
										)
									;
								}

								if (!LaunchPromise.f_IsSet())
								{
									LaunchPromise.f_SetException
										(
											DMibErrorInstance
											(
												fg_Format
												(
													"{} exited with '{}' before fully launched:\n{}"
													, ApplicationDirectory / _pApplication->m_Settings.m_Executable
													, ExitStatus
													, _pApplication->m_LastStdErr
												)
											)
										)
									;
								}

								pState->m_Cleanup.f_Clear();

								for (auto &Promise : _pApplication->m_OnRegisterDistributedApp)
									Promise.f_SetException(DMibErrorInstance("Application exited"));

								for (auto &Promise : _pApplication->m_OnStartedDistributedApp)
									Promise.f_SetException(DMibErrorInstance("Application exited"));

								_pApplication->m_OnRegisterDistributedApp.f_Clear();
								_pApplication->m_OnStartedDistributedApp.f_Clear();

								if (!_pApplication->m_bStopped)
									fp_ScheduleRelaunchApp(_pApplication);
							}
							break;
						}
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

			Application.m_LaunchID = fg_RandomID();

			auto fOnLaunchError = g_ActorFunctor / [this, _pApplication, pState, LaunchPromise = LaunchPromise.m_Promise](NStr::CStr _Error) -> TCFuture<void>
				{
					if (!_pApplication->m_Settings.m_bDistributedApp || _pApplication->m_AppInterface)
						co_return {};

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to start up before registering: {}", _pApplication->m_Name, _Error);

					fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << _Error, CAppManagerInterface::EStatusSeverity_Error);

					if (!LaunchPromise.f_IsSet())
						LaunchPromise.f_SetResult(CAppLaunchResult{_Error});

					pState->m_Cleanup.f_Clear();

					co_return {};
				}
			;

			if (!Application.m_EnvironmentHostAddress.f_IsEmpty())
			{
				// The application's distributed interface registers with the host. The agent supervises the process and forwards ticket
				// requests.
				NWeb::NHTTP::CUrl HostAddress;
				if (!HostAddress.f_Decode(Application.m_EnvironmentHostAddress))
					co_return DMibErrorInstance("Invalid environment host interface address '{}'"_f << Application.m_EnvironmentHostAddress);

				Application.m_ProcessLaunch = fg_ConstructActor<CDistributedAppInterfaceLaunchActor>
					(
						HostAddress
						, g_ActorFunctor / [this, LaunchID = Application.m_EnvironmentHostLaunchID]() -> TCFuture<CStr>
						{
							if (!mp_EnvironmentHostActor)
								co_return DMibErrorInstance("No environment host connected");

							co_return co_await mp_EnvironmentHostActor.f_CallActor(&CAppManagerEnvironmentHostInterface::f_RequestApplicationConnectionTicket)(LaunchID);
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
							if (_pApplication->m_bDeleted)
								co_return DMibErrorInstance("Application deleted");

							if (_pApplication->m_AssociatedHostID != _HostID)
							{
								_pApplication->m_AssociatedHostID = _HostID;
								fp_RebootPrevention_UpdateApplicationFlags(_pApplication->m_Name);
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
						, fg_Move(fOnLaunchError)
						, Application.m_Name
						, Application.m_LaunchID
						, false
					)
				;
			}

			auto LaunchSubscription = co_await Application.m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>()
				(&CProcessLaunchActor::f_Launch, Launch, fg_ThisActor(this))
				.f_Wrap()
			;

			if (_pApplication->m_bDeleted)
				co_return DMibErrorInstance("Application deleted");

			if (!LaunchSubscription)
			{
				pState->m_Cleanup.f_Clear();
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to launch app '{}': {}", _pApplication->m_Name, LaunchSubscription.f_GetExceptionStr());
				fp_ScheduleRelaunchApp(_pApplication);
				co_return LaunchSubscription.f_GetException();
			}

			_pApplication->m_ProcessLaunchSubscription = fg_Move(*LaunchSubscription);

			co_return co_await fg_Move(LaunchPromise.m_Future);
		}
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
