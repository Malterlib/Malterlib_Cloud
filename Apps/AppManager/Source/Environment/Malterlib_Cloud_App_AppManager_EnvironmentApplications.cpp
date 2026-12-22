// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cloud/FileTransfer>
#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_RemoveApplicationEnvironmentStorage(TCSharedPointer<CApplication> _pApplication)
	{
		auto pEnvironment = f_ApplicationRemoteStorageEnvironment(*_pApplication);
		if (!pEnvironment)
			co_return {};

		// Ask the agent to remove storage even if the package install may not have reached the guest. The removal can temporarily start a
		// manually stopped environment.
		auto StorageRemoval = pEnvironment->f_HoldForStorageRemoval();

		++_pApplication->m_nGuestWaits;
		auto EndGuestWait = g_OnScopeExit / [_pApplication]
			{
				--_pApplication->m_nGuestWaits;
			}
		;

		// The start can wait for a stop that never ends
		auto StartResult = co_await f_EnsureEnvironmentStarted(pEnvironment, EEnvironmentStart::mc_EvenIfStoppedManually)
			.f_Timeout(1800.0, "Timed out starting the environment to remove the application storage (30 minutes)")
			.f_Wrap()
		;

		// A forced removal can have removed the application meanwhile, which keeps the files unless it was told to delete them
		TCAsyncResult<void> Result;
		if (_pApplication->m_bDeleted)
			Result.f_SetException(DMibErrorInstance("Application '{}' was removed by another command"_f << _pApplication->m_Name));
		else if (!StartResult)
			Result.f_SetException(StartResult.f_GetException());
		else if (pEnvironment->m_AgentInterface)
		{
			Result = co_await pEnvironment->f_EndWithAgent<void>
				(
					[&]
					{
						return pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_RemoveApplicationStorage)
							(fg_TempCopy(_pApplication->m_Name))
							.f_Timeout(600.0, "Timed out removing the application storage in the environment")
						;
					}
				)
				.f_Wrap()
			;
		}
		else
			Result.f_SetException(DMibErrorInstance("The agent of environment '{}' disconnected"_f << pEnvironment->m_Name));

		if (!Result)
			co_return DMibErrorInstance(fg_AppManager_SanitizeGuestError(Result.f_GetExceptionStr(), 16 * 1024));

		co_return {};
	}

	// Stop a guest booted for cleanup after the last removal if it still has the manual-stop flag.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_StopEnvironmentAfterStorageRemoval(TCSharedPointer<CEnvironment> _pEnvironment, umint _nExplicitStarts)
	{
		auto pEnvironment = fg_Move(_pEnvironment);
		umint nExplicitStarts = _nExplicitStarts;

		auto fLastRemovalInStoppedEnvironment = [&]
			{
				return pEnvironment->m_nStorageRemovals == 0
					&& pEnvironment->m_bStoppedManually
					&& pEnvironment->m_nExplicitStarts == nExplicitStarts
					&& !pEnvironment->m_bDeleted
					&& !pEnvironment->m_bStopping
					&& !pEnvironment->m_bWindowOpen
					&& (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting)
				;
			}
		;

		if (fLastRemovalInStoppedEnvironment())
		{
			auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

			fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;

			co_await fp_WaitForPendingAgentConfigurations(pEnvironment, GuestDeferralsEnd).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "The environment agent configuration failed before the stop after removing the application storage")
			;

			auto GuestWorkClosed = pEnvironment->f_CloseGuestWorkWhileStopped();

			while (fLastRemovalInStoppedEnvironment() && pEnvironment->f_AgentUpdateDefersStop(GuestDeferralsEnd))
				co_await fg_Timeout(1.0);

			// Recheck after the waits because another storage removal can start in a different actor turn.
			if (fLastRemovalInStoppedEnvironment())
			{
				co_await fp_StopEnvironmentInternal(pEnvironment).f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the environment after removing the application storage")
				;
			}
		}

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::f_OnEnvironmentApplicationStateChange
		(
			TCSharedPointer<CEnvironment> const &_pEnvironment
			, CAppManagerEnvironmentInterface::CApplicationStateChange const &_Change
		)
	{
		auto *pFindApplication = mp_pThis->mp_Applications.f_FindEqual(_Change.m_Application);
		if (!pFindApplication)
			return;

		auto pApplication = *pFindApplication;

		if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
			return;

		// Wait for the application's own startup result before accepting non-error agent reports for a distributed application.
		if
		(
			_Change.m_StatusSeverity != CAppManagerInterface::EStatusSeverity_Error
			&& pApplication->m_Settings.m_bDistributedApp
			&& (!pApplication->m_bDistributedStartupFinished || !pApplication->m_AppInterface)
		)
		{
			return;
		}

		// Fail the waits for the registration and startup of the application
		if (_Change.m_StatusSeverity == CAppManagerInterface::EStatusSeverity_Error)
		{
			pApplication->m_bDistributedStartupFinished = false;
			mp_pThis->fp_AbortPendingDistributedAppWaits(*pApplication, _Change.m_Status);
			pApplication->m_bEnvironmentLaunchFailed = true;
		}

		// A stop in progress already set the status
		if (pApplication->m_bStopped && pApplication->m_bPendingStop)
			return;

		mp_pThis->fp_AppLaunchStateChanged(pApplication, _Change.m_Status, _Change.m_StatusSeverity);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_ConfirmEnvironmentAppStart(TCSharedPointer<CApplication> _pApplication)
	{
		// Losing the connection alone leaves application status unchanged so dependents do not stop during a brief disconnect.
		if (_pApplication->m_bDistributedStartupFinished && _pApplication->m_LaunchStatusSeverity == CAppManagerInterface::EStatusSeverity_None)
		{
			// A backup that began during the disconnect waits for these
			auto OnStarted = fg_Move(_pApplication->m_OnStartedDistributedApp);
			for (auto &Promise : OnStarted)
				Promise.f_SetResult();

			co_return {};
		}

		umint AppInterfaceAssignSequence = _pApplication->m_AppInterfaceAssignSequence;

		_pApplication->m_bDistributedStartupFinished = false;
		mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);

		auto StartResult = co_await mp_pThis->fp_WaitForApplicationStartResult(_pApplication).f_Wrap();

		if (_pApplication->m_bDeleted || _pApplication->m_bLaunching || _pApplication->m_AppInterfaceAssignSequence != AppInterfaceAssignSequence)
			co_return {};

		// The agent can report the exit of the process before its successful startup result arrives over the other connection
		if (StartResult && _pApplication->m_LaunchStatusSeverity == CAppManagerInterface::EStatusSeverity_Error)
			co_return {};

		// Keep the stop or disconnect status if the application startup result arrives after a stop began or the environment association
		// ended.
		bool bStopped = _pApplication->m_bStopped || !_pApplication->m_pLaunchedEnvironment;

		_pApplication->m_bDistributedStartupFinished = true;

		if (!StartResult)
		{
			CStr Error = fg_AppManager_SanitizeGuestError(StartResult.f_GetExceptionStr(), 16 * 1024);
			if (bStopped)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The startup of application '{}' ended after it stopped: {}", _pApplication->m_Name, Error);

				co_return {};
			}

			// A late report of the agent about the launch must not replace the error
			_pApplication->m_bDistributedStartupFinished = false;
			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << Error, CAppManagerInterface::EStatusSeverity_Error);

			co_return {};
		}

		auto OnStarted = fg_Move(_pApplication->m_OnStartedDistributedApp);
		for (auto &Promise : OnStarted)
			Promise.f_SetResult();

		if (!bStopped)
			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);

		co_return {};
	}

	// Start and configure the environment unless the update was cancelled. A transfer already in progress has its own cleanup and
	// cancellation path.
	auto CAppManagerActor::CEnvironmentManager::fp_PrepareEnvironmentForStage(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CEnvironment> _pEnvironment)
		-> TCFuture<void>
	{
		auto &State = *_pState;

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					return State.f_CheckAbort();
				}
			)
		;

		State.m_fOnInfo("Transferring the application files into the environment");

		if (_pEnvironment->m_bStoppedManually)
			co_return DMibErrorInstance("Environment '{}' was stopped. Start it with --environment-start."_f << _pEnvironment->m_Name);

		for (;;)
		{
			bool bStopping = _pEnvironment->m_bStopping || _pEnvironment->m_nStopsWaitingForStart;
			bool bStartsEnvironment = !_pEnvironment->m_bStarting && (!_pEnvironment->f_IsStarted() || bStopping);

			// Defer staging while a window client owns the VM and its agent is unavailable. The agent's registration or the end of the
			// session can retry the update.
			if (bStartsEnvironment && _pEnvironment->m_bWindowOpen)
			{
				State.m_bRefusedBeforeStop = true;
				co_return DMibErrorInstance("Environment '{}' is open in a window"_f << _pEnvironment->m_Name);
			}

			if (bStartsEnvironment && f_EnvironmentWaitsForSettingsRestart(_pEnvironment))
			{
				// Record the deferral now because the settings batch may have ended by the time the caller handles the refusal.
				State.m_bRefusedBeforeStop = true;
				co_return DMibErrorInstance("Environment '{}' waits for the restart of its settings change"_f << _pEnvironment->m_Name);
			}

			if (bStartsEnvironment && _pEnvironment->m_nAutoStartDelays && State.m_bAutomatic)
			{
				State.m_bRefusedBeforeStop = true;
				co_return DMibErrorInstance("Environment '{}' waits for the delay after a failed start"_f << _pEnvironment->m_Name);
			}

			if (_pEnvironment->m_bStarting || !bStopping)
				break;

			auto StopResult = co_await _pEnvironment->m_OnStopFinished.f_Insert().f_Future().f_Wrap();
			if (!StopResult)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Info
						, "Stop of environment '{}' before staging an application failed: {}"
						, _pEnvironment->m_Name
						, StopResult.f_GetExceptionStr()
					)
				;
			}
		}

		co_await f_EnsureEnvironmentStarted(_pEnvironment);

		// Wait for configuration before staging, since account creation can need tools installed by it.
		co_await (f_WaitForEnvironmentAgentConfiguration(_pEnvironment) % "Failed to configure the environment");

		co_return {};
	}

	auto CAppManagerActor::CEnvironmentManager::f_StageApplicationInEnvironment(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CEnvironment> _pEnvironment)
		-> TCFuture<void>
	{
		auto &State = *_pState;

		// The apply sends the old and the new file list in one message. Check that before an update stops the old version.
		{
			constexpr umint c_OtherData = 64 * 1024;
			constexpr umint c_LengthPrefix = sizeof(uint32);

			umint Size = c_OtherData;
			if (State.m_pVersionInfo && State.m_pVersionInfo->m_ExtraInfo.f_IsValid())
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to encode the extra info of the version");
				Size += State.m_pVersionInfo->m_ExtraInfo.f_ToString(nullptr).f_GetLen();
			}
			for (auto *pFiles : {&State.m_Files, &State.m_pApplication->m_Files})
			{
				for (auto &File : *pFiles)
					Size += File.f_GetLen() + c_LengthPrefix;
			}

			if (Size > CActorDistributionManager::mc_MaxMessageSize)
				co_return DMibErrorInstance("The file lists of application '{}' are too large to install it in an environment"_f << State.m_pApplication->m_Name);
		}

		++State.m_pApplication->m_nGuestWaits;
		auto EndGuestWait = g_OnScopeExit / [pApplication = State.m_pApplication]
			{
				--pApplication->m_nGuestWaits;
			}
		;

		co_await fp_PrepareEnvironmentForStage(_pState, _pEnvironment);

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		if (!_pEnvironment->m_AgentInterface)
			co_return DMibErrorInstance("The environment agent is not connected");

		State.m_StageSend = fg_ConstructActor<CFileTransferSend>(fg_TempCopy(State.m_TempraryPath));

		auto SendFilesResult = co_await fg_TempCopy(State.m_StageSend)(&CFileTransferSend::f_SendFiles, CFileTransferSend::CSendFilesOptions()).f_Wrap();
		if (!SendFilesResult)
		{
			if (State.m_StageSend)
				co_await fg_Move(State.m_StageSend).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");

			co_return SendFilesResult.f_GetException();
		}

		auto &Settings = State.m_pNewSettings ? *State.m_pNewSettings : State.m_pApplication->m_Settings;

		CAppManagerEnvironmentInterface::CApplicationStage Stage;
		Stage.m_Name = State.m_pApplication->m_Name;
		Stage.m_RunAsUser = Settings.m_RunAsUser;
		Stage.m_RunAsGroup = Settings.m_RunAsGroup;
		Stage.m_bRunAsUserHasShell = Settings.m_bRunAsUserHasShell;
		Stage.m_FilesGenerator = CFileTransferSendDownloadFile::fs_TranslateGenerator<CAppManagerEnvironmentInterface::CStageFile>(fg_Move(SendFilesResult->m_FilesGenerator));
		Stage.m_FilesGenerator->f_SetSubscription(fg_Move(SendFilesResult->m_Subscription));

		auto TransferResultFuture = fg_Move(SendFilesResult->m_Result);

		// Recheck the connection after creating the sender. The agent can disconnect during that wait.
		TCAsyncResult<CAppManagerEnvironmentInterface::CApplicationStageResult> StageResult;
		if (auto pException = State.f_CheckAbort())
			StageResult.f_SetException(pException); // A forced removal can have deleted the files in the environment meanwhile
		else if (_pEnvironment->m_AgentInterface)
		{
			State.m_nStageEnvironmentStops = _pEnvironment->m_nStops;

			StageResult = co_await _pEnvironment->f_EndWithAgent<CAppManagerEnvironmentInterface::CApplicationStageResult>
				(
					[&]
					{
						return _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StageApplicationFiles)
							(fg_Move(Stage))
							.f_Timeout(600.0, "Timed out starting to stage the application files in the environment (10 minutes)")
						;
					}
				)
				.f_Wrap()
			;
		}
		else
			StageResult.f_SetException(DMibErrorInstance("The environment agent disconnected before the application files were staged"));

		if (!StageResult)
		{
			if (State.m_StageSend)
				co_await fg_Move(State.m_StageSend).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");

			co_await fg_Move(TransferResultFuture).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "The aborted application file transfer failed");

			co_return DMibErrorInstance(fg_AppManager_SanitizeGuestError(StageResult.f_GetExceptionStr(), 16 * 1024));
		}

		State.m_fStageFinish = fg_Move(StageResult->m_fFinish);

		auto TransferResult = co_await _pEnvironment->f_EndWithAgent<CFileTransferResult>
			(
				[&]
				{
					return fg_Move(TransferResultFuture).f_Timeout(60.0 * 60.0, "Timed out transferring the application files into the environment (1 hour)");
				}
			)
			.f_Wrap()
		;

		if (State.m_StageSend)
			co_await fg_Move(State.m_StageSend).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");

		if (!TransferResult || State.f_CheckAbort())
		{
			CExceptionPointer pException;
			if (!TransferResult)
				pException = TransferResult.f_GetException();

			// A guest receiver error can arrive at the sender as cancellation. Use the finish reply to report the original error.
			bool bAbortedByAgent = !TransferResult && TransferResult.f_GetExceptionStr() == "File transfer aborted";
			if (bAbortedByAgent && !State.f_CheckAbort() && !State.m_fStageFinish.f_IsEmpty() && State.m_fStageFinish.f_GetFunctor())
			{
				auto FinishResult = co_await _pEnvironment->f_EndWithAgent<void>
					(
						[&]
						{
							return State.m_fStageFinish().f_Timeout(60.0, "Timed out waiting for why the environment aborted the file transfer");
						}
					)
					.f_Wrap()
				;
				if (!FinishResult)
					pException = DMibErrorInstance(fg_AppManager_SanitizeGuestError(FinishResult.f_GetExceptionStr(), 16 * 1024));
			}

			if (!State.m_fStageFinish.f_IsEmpty())
			{
				co_await fg_Move(State.m_fStageFinish).f_Destroy().f_Timeout(10.0, "Timed out waiting for the environment to release the stage").f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage finish functor")
				;
			}

			if (auto pAbortException = State.f_CheckAbort())
				co_return pAbortException;

			co_return pException;
		}

		if (State.m_fStageFinish.f_IsEmpty() || !State.m_fStageFinish.f_GetFunctor())
			co_return DMibErrorInstance("The application staging was aborted");

		// Wait for both transfer and guest ownership assignment. Destroying the finish functor can interrupt a receive whose wait ended.
		auto FinishResult = co_await _pEnvironment->f_EndWithAgent<void>
			(
				[&]
				{
					return State.m_fStageFinish().f_Timeout(60.0 * 60.0, "Timed out finishing the application stage in the environment (1 hour)");
				}
			)
			.f_Wrap()
		;

		if (!State.m_fStageFinish.f_IsEmpty())
		{
			co_await fg_Move(State.m_fStageFinish).f_Destroy().f_Timeout(10.0, "Timed out waiting for the environment to release the stage").f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage finish functor")
			;
		}

		if (!FinishResult)
			co_return DMibErrorInstance(fg_AppManager_SanitizeGuestError(FinishResult.f_GetExceptionStr(), 16 * 1024));

		State.m_AgentStageID = StageResult->m_StageID;

		State.m_TempraryPath = StageResult->m_StageDirectory;

		// Register cleanup so a stage prepared but never applied can be discarded if the agent is still reachable.
		{
			auto pEnvironment = _pEnvironment;
			CStr Name = State.m_pApplication->m_Name;
			CStr StageID = State.m_AgentStageID;
			State.m_AgentStageCleanup = g_ActorSubscription / [pEnvironment, Name, StageID]() -> TCFuture<void>
				{
					if (pEnvironment->m_bDeleted || !pEnvironment->m_AgentInterface)
						co_return {};

					co_await pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_DiscardApplicationStage)
						(Name, StageID)
						.f_Timeout(120.0, "Timed out discarding the application stage")
						.f_Wrap()
						> fg_LogError("Malterlib/Cloud/AppManager", "Failed to discard the application stage in the environment")
					;

					co_return {};
				}
			;
		}

		if (State.m_TemporaryDirectoryCleanup)
			co_await State.m_TemporaryDirectoryCleanup->f_Destroy();
		if (State.m_DownloadDirectoryCleanup)
			co_await State.m_DownloadDirectoryCleanup->f_Destroy();
		State.m_DownloadDirectoryCleanup.f_Clear();
		State.m_TemporaryDirectoryCleanup.f_Clear();

		co_return {};
	}
}
