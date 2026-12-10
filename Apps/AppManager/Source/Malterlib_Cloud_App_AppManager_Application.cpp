// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::CApplication::f_Clear()
	{
		m_ProcessLaunch.f_Set<0>();
		m_ProcessLaunchSubscription.f_Clear();
		f_ClearEnvironmentLaunch();
		m_bLaunched = false;
	}

	// Revoke an unused connection ticket when its launch ends so the environment cannot connect as the application later.
	void CAppManagerActor::CApplication::f_ClearEnvironmentLaunch()
	{
		m_pLaunchedEnvironment = nullptr;
		m_EnvironmentTicketID.f_Clear();
		m_EnvironmentTicketSubscription = {};
	}

	void CAppManagerActor::CApplication::f_AbortPendingLaunches()
	{
		for (auto &fOnFinished : m_OnLaunchFinished)
			fOnFinished(true);
		m_OnLaunchFinished.f_Clear();
		for (auto &Promise : m_OnRegisterDistributedApp)
			Promise.f_SetException(DMibErrorInstance("Aborted launch"));
		for (auto &Promise : m_OnStartedDistributedApp)
			Promise.f_SetException(DMibErrorInstance("Aborted launch"));

		m_OnRegisterDistributedApp.f_Clear();
		m_OnStartedDistributedApp.f_Clear();
	}

	void CAppManagerActor::CApplication::f_Delete()
	{
		f_AbortPendingLaunches();
		f_Clear();

		fg_Move(m_StatusSensorReporterSequencer).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy application status reporter sequencer");
		fg_Move(m_StatusSensorReporter.m_fReportReadings).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy application status reporter");

		m_bDeleted = true;
		m_pParentApplication = nullptr;
		m_ChildrenLink.f_Unlink();
		for (auto &Child : m_Children)
			Child.m_pParentApplication = nullptr;
		m_Children.f_Clear();

		{
			auto OnOperationInProgressFinished = fg_Move(m_OnOperationInProgressFinished);
			for (auto &OnFinished : OnOperationInProgressFinished)
				OnFinished.f_SetResult();
		}
	}

	bool CAppManagerActor::CApplication::f_NeedsEncryption() const
	{
		if (!m_Settings.m_EncryptionStorage.f_IsEmpty())
			return true;
		if (m_pParentApplication && m_pParentApplication->f_NeedsEncryption())
			return true;
		return false;
	}

	bool CAppManagerActor::CApplication::f_EncryptionOpened() const
	{
		if (m_pParentApplication && !m_pParentApplication->f_EncryptionOpened())
			return false;

		if (m_Settings.m_EncryptionStorage.f_IsEmpty())
			return true;

		return m_bEncryptionOpened;
	}

	bool CAppManagerActor::CApplication::f_EncryptionClosing() const
	{
		if (m_pParentApplication && m_pParentApplication->f_EncryptionClosing())
			return true;

		return m_bClosingEncryption;
	}

	bool CAppManagerActor::CApplication::f_IsChildApp() const
	{
		return !m_Settings.m_ParentApplication.f_IsEmpty();
	}

	// Returns the platform of a non-self-update application named SelfUpdate.<Platform> whose installed version matches that platform. Returns
	// an empty string for other applications. Application names are assigned by a trusted caller.
	CStr CAppManagerActor::CApplication::f_AgentDistributionPlatform() const
	{
		if (m_Settings.m_bSelfUpdateSource || !m_Name.f_StartsWith("SelfUpdate."))
			return {};

		CStr Platform = m_Name.f_Extract(CStr("SelfUpdate.").f_GetLen());
		if (Platform != m_LastInstalledVersion.m_Platform)
			return {};

		return Platform;
	}

	bool CAppManagerActor::CApplication::f_IsLaunched() const
	{
		return m_bLaunching || !m_ProcessLaunch.f_IsOfType<void>() || m_bLaunched;
	}

	// Reports whether all in-progress work is waiting for container or VM guests.
	bool CAppManagerActor::CApplication::f_InProgressWaitsOnlyForGuest() const
	{
		auto fHostWork = [](CApplication const &_Application)
			{
				return _Application.m_bOperationInProgress && !_Application.m_nGuestWaits;
			}
		;

		if (fHostWork(*this))
			return false;

		if (m_pParentApplication && fHostWork(*m_pParentApplication))
			return false;

		for (auto &Child : m_Children)
		{
			if (fHostWork(Child))
				return false;
		}

		return true;
	}

	bool CAppManagerActor::CApplication::f_IsInProgress() const
	{
		if (m_bOperationInProgress)
			return true;

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return true;

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return true;
		}

		return false;
	}

	TCFuture<void> CAppManagerActor::CApplication::f_InProgressWait()
	{
		if (m_bOperationInProgress)
			return m_OnOperationInProgressFinished.f_Insert().f_Future();

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return m_pParentApplication->m_OnOperationInProgressFinished.f_Insert().f_Future();

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return Child.m_OnOperationInProgressFinished.f_Insert().f_Future();
		}

		DNeverGetHere;

		return {};
	}

	CStr CAppManagerActor::CApplication::f_InProgressDescription() const
	{
		if (m_bOperationInProgress)
			return m_OperationInProgressDescription;

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return m_pParentApplication->m_OperationInProgressDescription;

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return Child.m_OperationInProgressDescription;
		}

		DNeverGetHere;

		return {};
	}

	fp64 CAppManagerActor::CApplication::f_InProgressTime() const
	{
		if (m_bOperationInProgress)
			return m_OperationInProgressStopwatch.f_GetTime();

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return m_pParentApplication->m_OperationInProgressStopwatch.f_GetTime();

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return Child.m_OperationInProgressStopwatch.f_GetTime();
		}

		DNeverGetHere;

		return {};
	}

	CActorSubscription CAppManagerActor::CApplication::f_SetInProgress(CStr const &_Description)
	{
		DRequire(!f_IsInProgress());
		m_bOperationInProgress = true;
		m_OperationInProgressDescription = _Description;
		m_OperationInProgressStopwatch.f_Start();
		return g_ActorSubscription / [pThis = m_pThis, pApplication = TCSharedPointer<CApplication>(fg_Explicit(this))]
			{
				DCheck(pApplication->m_bOperationInProgress);
				pApplication->m_bOperationInProgress = false;
				auto OnOperationInProgressFinished = fg_Move(pApplication->m_OnOperationInProgressFinished);
				for (auto &OnFinished : OnOperationInProgressFinished)
					OnFinished.f_SetResult();

				pThis->fp_UpdateApplicationDependencies();
			}
		;
	}

	static constexpr double gc_InProgressWaitTimeout = 120_seconds;

	TCFuture<CActorSubscription> CAppManagerActor::fp_SetInProgressWithWait(TCSharedPointer<CApplication> _pApplication, CStr _Description)
	{
		if (_pApplication->f_IsInProgress())
		{
			CStopwatch WaitTime{true};
			fp64 TimeoutTime = gc_InProgressWaitTimeout;
			while (_pApplication->f_IsInProgress())
			{
				CStr ErrorMessage = "Timed out waiting for in progress application operation to finish: {}"_f << _pApplication->f_InProgressDescription();
				auto Timeout = TimeoutTime - WaitTime.f_GetTime();
				if (Timeout < 0.001)
					co_return DMibErrorInstance(ErrorMessage);

				co_await _pApplication->f_InProgressWait().f_Timeout(Timeout - WaitTime.f_GetTime(), ErrorMessage);

				if (_pApplication->m_bDeleted)
					co_return DMibErrorInstance("Application was deleted while waiting for in progress operation to finish");
			}
		}

		co_return _pApplication->f_SetInProgress(_Description);
	}

	void CAppManagerActor::fp_ReportInProgress(TCSharedPointer<CCommandLineControl> const &_pCommandLine, CStr const &_ApplicationName)
	{
		auto *pApplication = mp_Applications.f_FindEqual(_ApplicationName);
		if (!pApplication || !(*pApplication)->f_IsInProgress())
			return;

		*_pCommandLine
			%= "Application has an operation '{}' that has been in progress for {}. Will wait for operation to finish for {} before timing out.\n"_f
			<< (*pApplication)->f_InProgressDescription()
			<< NTime::fg_SecondsDurationToHumanReadable((*pApplication)->f_InProgressTime())
			<< NTime::fg_SecondsDurationToHumanReadable(gc_InProgressWaitTimeout)
		;
	}

	TCFuture<uint32> CAppManagerActor::CApplication::f_Stop(EStopFlag _Flags)
	{
		return fg_CallSafe
			(
				TCFunctionMovable<TCFuture<uint32> ()>
				(
					[_Flags, pApplication = TCSharedPointer<CApplication>(fg_Explicit(this))]() mutable -> TCFuture<uint32>
					{
						if (pApplication->m_bDeleted)
							co_return 0;

						if (_Flags & EStopFlag_PreventLaunchUser)
							pApplication->m_bPreventLaunch_User = true;
						if (_Flags & EStopFlag_PreventLaunchUpdate)
							pApplication->m_bPreventLaunch_Update = true;

						TCFuture<void> SaveStateFuture;

						if (_Flags & (EStopFlag_PreventLaunchUser | EStopFlag_PreventLaunchUpdate))
							SaveStateFuture = pApplication->m_pThis->fp_UpdateApplicationJson(pApplication);
						else
							SaveStateFuture = g_Void;

						bool bWasStopped = pApplication->m_bStopped && !pApplication->m_bStopIncomplete;
						pApplication->m_bLaunched = false;
						pApplication->m_bStopped = true;
						pApplication->m_bStopIncomplete = true;

						// The stop that closes encryption also stops its environments. Waiting for that stop from one of those applications
						// would deadlock.
						if (pApplication->m_bPendingStop && pApplication->m_bClosingEncryption)
							co_return 0;

						// An automatic stop that ends early, as when a dependent fails to stop, keeps the launch for when the process has
						// ended, as an environment teardown ends it.
						if (_Flags & EStopFlag_AutoStart)
							pApplication->m_bAutoStart = true;

						while (pApplication->m_bPendingStop)
							co_await pApplication->m_OnStops.f_Insert().f_Future();

						pApplication->m_bPendingStop = true;
						++pApplication->m_StopSequence;

						bool bSuccessfulStop = false;
						auto Cleanup = g_OnScopeExit / [&, pApplication]
							{
								pApplication->m_bPendingStop = false;
								auto OnStops = fg_Move(pApplication->m_OnStops);
								for (auto &OnStop : OnStops)
								{
									if (bSuccessfulStop)
										OnStop.f_SetResult();
									else
										OnStop.f_SetException(DMibErrorInstance("Pending stop failed"));
								}

								// A dependency pass during the stop skips an application that is stopped without automatic start, which the end of an
								// automatic stop changes, so a pass that the dependency it waits for made can have skipped it. A stop that failed can
								// leave the process running, so the launch keeps waiting for a stop that completes, unless neither a launcher nor the
								// agent of an environment can reach the process any more, as when the agent disconnected during the stop: no stop would
								// complete then, and fp_AutoStartApp launches the application. That includes a stop that failed before it reached the
								// process, as when a dependent failed to stop, of an application without a process to stop.
								bool bProcessReachable = pApplication->m_pLaunchedEnvironment || !pApplication->m_ProcessLaunch.f_IsOfType<void>();
								if ((!bSuccessfulStop || pApplication->m_bStopIncomplete) && bProcessReachable)
								{
									// The initial startup counts the application as settled once the stop ended, which a pass during the stop
									// didn't, and m_bStopIncomplete keeps its launch waiting
									auto &This = *pApplication->m_pThis;
									if (!This.mp_InitialStartupResult.f_IsSet() && !This.mp_bStoppingApp)
										This.fp_UpdateApplicationDependencies();

									return;
								}

								bool bAutoLaunchWaited = fg_Exchange(pApplication->m_bAutoLaunchWaitsForStop, false);
								bool bAutoStartAfterStop = pApplication->m_bStopped && pApplication->m_bAutoStart;
								if ((bAutoLaunchWaited || bAutoStartAfterStop) && !pApplication->m_pThis->mp_bStoppingApp)
									pApplication->m_pThis->fp_UpdateApplicationDependencies();
							}
						;

						// Stop children and dependents before this application. Await host stops first so only the remaining wait counts as a
						// guest deferral. A host stop counts as host work even while it waits on guests of its own, and so does the stop of a guest
						// application with host applications among its dependents, also after those have stopped.
						TCFutureVector<uint32> HostChildrenCloses;
						TCFutureVector<uint32> GuestChildrenCloses;
						TCVector<CStr> HostChildrenEnvironments;
						TCVector<CStr> GuestChildrenEnvironments;
						for (auto &pDependent : pApplication->f_GetDependents())
						{
							bool bGuestOnly = pApplication->m_pThis->fp_StopWaitsOnlyForGuests(*pDependent);
							pDependent->f_Stop(EStopFlag_AutoStart) > (bGuestOnly ? GuestChildrenCloses : HostChildrenCloses);
							(bGuestOnly ? GuestChildrenEnvironments : HostChildrenEnvironments).f_Insert(pDependent->m_Settings.m_LaunchEnvironment);
						}

						for (auto &ChildApp : pApplication->m_Children)
						{
							bool bGuestOnly = pApplication->m_pThis->fp_StopWaitsOnlyForGuests(ChildApp);
							ChildApp.f_Stop(EStopFlag_AutoStart) > (bGuestOnly ? GuestChildrenCloses : HostChildrenCloses);
							(bGuestOnly ? GuestChildrenEnvironments : HostChildrenEnvironments).f_Insert(ChildApp.m_Settings.m_LaunchEnvironment);
						}

						bool bChildrenGuestWait = !GuestChildrenCloses.f_IsEmpty();

						pApplication->m_pThis->fp_AppLaunchStateChanged(pApplication, "Stopping", CAppManagerInterface::EStatusSeverity_Warning);

						auto [HostChildrenCloseResults, SaveStateResult] = co_await ((fg_AllDoneWrapped(HostChildrenCloses) + fg_Move(SaveStateFuture)) % "Failed to stop child application");

						if (bChildrenGuestWait)
							++pApplication->m_nGuestWaits;
						auto EndChildrenGuestWait = g_OnScopeExit / [pApplication, bChildrenGuestWait]
							{
								if (bChildrenGuestWait)
									--pApplication->m_nGuestWaits;
							}
						;

						auto GuestChildrenCloseResults = co_await fg_AllDoneWrapped(GuestChildrenCloses);

						EndChildrenGuestWait.f_Clear();
						if (bChildrenGuestWait)
							--pApplication->m_nGuestWaits;

						// Force-stop marks the environment before attempting to terminate its guest processes. Application stop errors from that
						// environment are logged without failing this host stop, also when they came from a host application that depends on it.
						auto fForceStopped = [&](CStr const &_Environment)
							{
								auto *pEnvironment = pApplication->m_pThis->mp_Environments.f_FindEqual(_Environment);
								return pEnvironment && (*pEnvironment)->m_bForceStopped;
							}
						;

						CStr ChildCloseErrors;
						auto fAddChildCloseErrors = [&](auto const &_CloseResults, TCVector<CStr> const &_Environments)
							{
								for (umint iChild = 0; iChild < _CloseResults.f_GetLen(); ++iChild)
								{
									auto &CloseResult = _CloseResults[iChild];
									if (CloseResult)
										continue;

									if (fForceStopped(_Environments[iChild]))
									{
										DMibLogWithCategory
											(
												Malterlib/Cloud/AppManager
												, Warning
												, "Stopping application '{}' after an application in the force-stopped environment '{}' failed to stop: {}"
												, pApplication->m_Name
												, _Environments[iChild]
												, CloseResult.f_GetExceptionStr()
											)
										;
										continue;
									}

									fg_AddStrSep(ChildCloseErrors, CloseResult.f_GetExceptionStr(), "\n");
								}
							}
						;

						fAddChildCloseErrors(HostChildrenCloseResults, HostChildrenEnvironments);
						fAddChildCloseErrors(GuestChildrenCloseResults, GuestChildrenEnvironments);

						if (!ChildCloseErrors.f_IsEmpty())
							co_return DMibErrorInstance(fg_Format("Errors stopping child applications: {}", ChildCloseErrors));

						TCAsyncResult<uint32> StopResult;
						if (pApplication->m_pLaunchedEnvironment)
						{
							auto pEnvironment = pApplication->m_pLaunchedEnvironment;
							pApplication->f_ClearEnvironmentLaunch();

							pApplication->m_pStoppingEnvironment = pEnvironment;
							auto FinishEnvironmentStop = g_OnScopeExit / [pApplication]
								{
									pApplication->m_pStoppingEnvironment = nullptr;
									auto OnFinished = fg_Move(pApplication->m_OnEnvironmentStopFinished);
									for (auto &Promise : OnFinished)
										Promise.f_SetResult();
								}
							;

							// Cancel pending registration and startup waits so the launch does not wait for its timeout.
							pApplication->m_pThis->fp_AbortPendingDistributedAppWaits(*pApplication, "Application was stopped");

							if (pEnvironment->m_AgentInterface && !pApplication->m_bDeleted)
							{
								// Pre-stop and stop calls for Local environments count as host work.
								bool bGuestWait = pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local;
								if (bGuestWait)
									++pApplication->m_nGuestWaits;
								auto EndGuestWait = g_OnScopeExit / [pApplication, bGuestWait]
									{
										if (bGuestWait)
											--pApplication->m_nGuestWaits;
									}
								;

								// Pre-stop goes through the host's distributed app interface. The environment agent supervises the process. During
								// shutdown, the force-stop of the environment at the graceful deadline ends these calls.
								if (pApplication->m_AppInterface && pApplication->m_AppInterface->f_InterfaceVersion() >= CDistributedAppInterfaceClient::EProtocolVersion_SupportPreStop)
								{
									DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Pre-stopping application '{}'", pApplication->m_Name);

									auto PreStopResult = co_await pApplication->m_AppInterface.f_CallActor(&CDistributedAppInterfaceClient::f_PreStop)()
										.f_Timeout(60.0 * 60.0, "Timed out waiting for application pre stop (1 hour)")
										.f_Wrap()
									;

									if (!PreStopResult)
										DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error pre-stopping application: {}", PreStopResult.f_GetExceptionStr());
									else if (pApplication->m_BackupClient)
									{
										// Keep the backup running until the pre-stop hook returns.
										auto DestroyBackupResult = co_await fg_Move(pApplication->m_BackupClient).f_Destroy().f_Wrap();
										if (!DestroyBackupResult)
											DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error stopping application backup: {}", DestroyBackupResult.f_GetExceptionStr());
									}
								}

								// A forced removal during pre-stop can free the name for a new application. The agent stop must not reach that
								// replacement.
								auto *pCurrentApplication = pApplication->m_pThis->mp_Applications.f_FindEqual(pApplication->m_Name);
								bool bReplaced = pCurrentApplication && *pCurrentApplication != pApplication && (*pCurrentApplication)->m_pLaunchedEnvironment == pEnvironment;

								if (bReplaced)
									StopResult.f_SetResult(0);
								else if (!pEnvironment->m_AgentInterface)
									StopResult.f_SetException(DMibErrorInstance("The agent of environment '{}' disconnected during the stop"_f << pEnvironment->m_Name));
								else
								{
									DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Stopping application '{}' in environment '{}'", pApplication->m_Name, pEnvironment->m_Name);
									StopResult = co_await pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
										(pApplication->m_Name)
										.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
										.f_Wrap()
									;
								}

								// Restore the environment association after a failed stop so the next stop can reach the surviving process
								// through its agent. Applications stop within 90 seconds, so a stop that timed out after an hour had an agent that
								// stopped answering, and a result it sends later isn't awaited: the launch waits for a stop that completes, like
								// --application-stop or the stop of the environment, which ends the association.
								if (!StopResult && pEnvironment->m_AgentInterface && !pApplication->m_pLaunchedEnvironment && !pApplication->m_bDeleted)
									pApplication->m_pLaunchedEnvironment = pEnvironment;
							}
							else
								StopResult.f_SetResult(0);
						}
						else if (pApplication->m_ProcessLaunch.f_IsOfType<void>() || bWasStopped || pApplication->m_bDeleted)
							StopResult.f_SetResult(0);
						else
						{
							bool bRanPreStop = false;

							TCAsyncResult<void> PreStopResult;
							if (pApplication->m_AppInterface && pApplication->m_AppInterface->f_InterfaceVersion() >= CDistributedAppInterfaceClient::EProtocolVersion_SupportPreStop)
							{
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Pre-stopping application '{}'", pApplication->m_Name);
								bRanPreStop = true;

								PreStopResult = co_await pApplication->m_AppInterface.f_CallActor(&CDistributedAppInterfaceClient::f_PreStop)()
									.f_Timeout(60.0 * 60.0, "Timed out waiting for application pre stop (1 hour)")
									.f_Wrap()
								;
								if (!PreStopResult)
									DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error pre-stopping application: {}", PreStopResult.f_GetExceptionStr());
							}
							else
								PreStopResult.f_SetResult();

							CLogError LogError("Malterlib/Cloud/AppManager");

							if (bRanPreStop && pApplication->m_BackupClient && PreStopResult)
							{
								auto DestroyBackupResult = co_await fg_Move(pApplication->m_BackupClient).f_Destroy().f_Wrap();

								if (!DestroyBackupResult)
									LogError.f_Log("Error stopping application backup", DestroyBackupResult);
							}

							DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Stopping process '{}'", pApplication->m_Name);

							if (pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInterfaceLaunchActor>>())
								StopResult = co_await pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>()(&CProcessLaunchActor::f_StopProcess).f_Wrap();
							else if (pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInProcessActor>>())
							{
								// A teardown that ran past its time fails the stop, so an update doesn't replace an application that can still hold
								// what it uses. The launcher is destroyed either way and the teardown goes on without it, so the next stop finds
								// nothing left to stop and a retried update goes ahead: an in-process application whose destroy runs past its
								// kill-hosts timeout has a bug of its own, which the failed stop reports.
								auto InProcessLaunch = pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>();
								auto StopAppResult = co_await InProcessLaunch(&CDistributedAppInProcessActor::f_StopApp).f_Wrap();
								auto Result = co_await fg_Move(InProcessLaunch).f_Destroy().f_Wrap();
								if (!Result)
									StopResult.f_SetException(fg_Move(Result));
								else if (!StopAppResult)
								{
									StopResult.f_SetException(fg_Move(StopAppResult));
									pApplication->f_Clear();
								}
								else
									StopResult.f_SetResult(0);
							}
							else
								StopResult.f_SetException(DMibErrorInstance("Application no longer running, cannot stop"));

							if (!StopResult)
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error stopping application: {}", StopResult.f_GetExceptionStr());
							else
							{
								if (*StopResult)
									DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Application '{}' exited with non 0 status: {}", pApplication->m_Name, *StopResult);
								else
									DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Application '{}' exited cleanly", pApplication->m_Name);
								pApplication->f_Clear();
							}
						}

						// A failed stop can leave the process running, so the next stop tries again
						pApplication->m_bStopIncomplete = !StopResult;

						if (pApplication->m_LaunchStatusSeverity == CAppManagerInterface::EStatusSeverity_None || pApplication->m_LaunchStatus == "Stopping")
							pApplication->m_pThis->fp_AppLaunchStateChanged(pApplication, "Stopped", CAppManagerInterface::EStatusSeverity_Warning);

						if (pApplication->m_BackupClient)
						{
							auto BackupDestroyResult = co_await fg_Move(pApplication->m_BackupClient).f_Destroy().f_Wrap();
							if (!BackupDestroyResult)
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error stopping application backup: {}", BackupDestroyResult.f_GetExceptionStr());
						}

						pApplication->m_bAutoStart = (_Flags & EStopFlag_AutoStart) != 0;

						if (_Flags & EStopFlag_CloseEncryption)
						{
							if (!StopResult)
								co_return DMibErrorInstance(fg_Format("Error stopping process, cannot close encryption: {}", StopResult.f_GetExceptionStr()));

							if (pApplication->m_bDeleted)
								co_return 0;

							auto CloseEncryptionResult = co_await pApplication->f_CloseEncryption(*StopResult).f_Wrap();
							if (!CloseEncryptionResult)
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Error closing encryption: {}", CloseEncryptionResult.f_GetExceptionStr());

							bSuccessfulStop = true;

							co_return fg_Move(CloseEncryptionResult);
						}

						bSuccessfulStop = true;

						co_return fg_Move(StopResult);
					}
				)
			)
		;
	}

	CStr CAppManagerActor::CApplication::f_GetDirectory()
	{
		if (!m_DirectoryOverride.f_IsEmpty())
			return m_DirectoryOverride;

		if (f_IsChildApp())
			return fg_Format("{}/App/{}/{}", m_pThis->mp_State.m_RootDirectory, m_Settings.m_ParentApplication, m_Name);
		else
			return fg_Format("{}/App/{}", m_pThis->mp_State.m_RootDirectory, m_Name);
	}

	TCFuture<uint32> CAppManagerActor::CApplication::f_CloseEncryption(uint32 _Status)
	{
		return fg_CallSafe
			(
				TCFunctionMovable<TCFuture<uint32> ()>
				(
					[this, _Status, pApplication = TCSharedPointer<CApplication>(fg_Explicit(this))]() -> TCFuture<uint32>
					{
						if (m_Settings.m_EncryptionStorage.f_IsEmpty() || !m_bEncryptionOpened)
							co_return _Status;

						auto CloseResult = co_await m_pThis->fp_ChangeEncryption(pApplication, EEncryptOperation_Close, false).f_Wrap();

						// Automatic updates skip the applications of environments whose storage closes. A close that fails can have unmounted the file
						// system before the close of its device failed, and updates would then write to the unencrypted mount point, so the storage
						// counts as open again only while its directory is still mounted, and otherwise stays closed until it is opened again. The close
						// leaves m_bClosingEncryption set for this function to clear, so starts and stagings stay refused until the storage state is known.
						if (!CloseResult)
						{
							if (!m_bEncryptionOpened)
							{
								m_bClosingEncryption = false;
								co_return CloseResult.f_GetException();
							}

							auto BlockingActorCheckout = fg_BlockingActor();
							auto MountedResult = co_await
								(
									g_Dispatch(BlockingActorCheckout) / [Directory = f_GetDirectory()]() -> bool
									{
										for (auto &Mount : CFile::fs_GetMounts(EFileMountType_Block | EFileMountType_Special | EFileMountType_Local | EFileMountType_Remote))
										{
											if (Mount == Directory)
												return true;
										}

										return false;
									}
								)
								.f_Wrap()
							;

							if (!MountedResult)
							{
								DMibLogWithCategory
									(
										Malterlib/Cloud/AppManager
										, Error
										, "Failed to check whether the encrypted storage of '{}' is still mounted: {}"
										, m_Name
										, MountedResult.f_GetExceptionStr()
									)
								;
							}

							m_bClosingEncryption = false;
							if (m_bEncryptionOpened)
								m_pThis->fp_AppEncryptionStateChanged(pApplication, MountedResult && *MountedResult);
							else
								m_pThis->fp_UpdateApplicationDependencies();

							co_return CloseResult.f_GetException();
						}

						m_bClosingEncryption = false;

						co_return _Status;
					}
				)
			)
		;
	}

	void CAppManagerActor::fp_AppLaunchStateChanged(TCSharedPointer<CApplication> const &_pApplication, CStr const &_State, CAppManagerInterface::EStatusSeverity _Severity)
	{
		fp_SetAppLaunchStatus(_pApplication, _State, _Severity);
		fp_UpdateApplicationDependencies();
	}
}
