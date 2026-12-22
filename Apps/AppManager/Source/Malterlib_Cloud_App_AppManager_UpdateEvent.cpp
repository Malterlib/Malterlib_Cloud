// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CAppManagerInterfaceImplementation::f_SubscribeUpdateNotifications(CSubscribeUpdateNotifications _Params)
		-> NConcurrency::TCFuture<NConcurrency::TCActorSubscriptionWithID<>>
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();
		auto CallingHostInfo = fg_GetCallingHostInfo();

		NContainer::TCVector<NStr::CStr> Permissions = {"AppManager/CommandAll", "AppManager/Command/ApplicationSubscribeUpdates"};

		bool bHasPermission = co_await
			(
				pThis->mp_Permissions.f_HasPermission("Subscribe to update notifications", Permissions) % "Permission denied subscribing to update notifications" % Auditor
			)
		;
		if (!bHasPermission)
			co_return Auditor.f_AccessDenied("(Subscribe to update notifications)", Permissions);

		co_return pThis->mp_pUpdateNotifier->f_Subscribe(fg_Move(_Params), CallingHostInfo, Auditor);
	}

	TCFuture<void> CAppManagerActor::fp_OnUpdateEvent(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, EUpdateStage _Stage, NStr::CStr _Message)
	{
		auto &Application = *_pState->m_pApplication;

		// Capture the installed build before the notification can suspend. A completion for an older build must leave a replacement's state
		// alone.
		CInstalledVersion Installed{Application.m_LastInstalledVersion, Application.m_LastInstalledVersionInfo};

		if (fp_IsRemovedSelfUpdateSource(*_pState))
			co_return {};

		// CloudManager keeps the latest update ID it sees. Suppress a superseded self-update notification so it cannot replace the newer
		// attempt's status.
		if (_pState->m_bPendingSelfUpdate && _pState->m_bSuperseded)
		{
			if (fp_RecordSupersededSelfUpdateFinished(*_pState, _Stage, Installed))
			{
				co_await fp_UpdateApplicationJson(_pState->m_pApplication);
				co_return {};
			}

			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Not recording the result of self-update version {} of application '{}', since another update recorded its attempt"
					, _pState->m_VersionID
					, Application.m_Name
				)
			;

			co_return {};
		}

		if
		(
			_Stage == EUpdateStage::EUpdateStage_Finished
			&& _pState->m_bPendingSelfUpdate
			&& (Installed.m_Version != _pState->m_VersionID || Installed.m_Info.m_Time != _pState->m_VersionTime)
		)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Not recording self-update version {} of application '{}' as finished, since another update replaced it"
					, _pState->m_VersionID
					, Application.m_Name
				)
			;

			co_return {};
		}

		// An update such as a dry run can own the displayed stage without ever recording an attempt. Startup already consumed the pending
		// record, so record the self-update result without taking ownership of the stage.
		bool bOtherUpdateRunning = _pState->m_bPendingSelfUpdate && fp_IsOtherUpdateRunning(*_pState);

		CAppManagerInterface::CUpdateNotification Notification;
		Notification.m_Application = Application.m_Name;
		Notification.m_Message = _Message;
		Notification.m_VersionID = _pState->m_VersionID;
		Notification.m_VersionTime = _pState->m_VersionTime;
		Notification.m_Stage = _Stage;
		Notification.m_UpdateTime = _pState->m_pStopwatch->f_GetTime();
		Notification.m_StartUpdateTime = _pState->m_StartUpdateTime;
		Notification.m_UpdateID = _pState->m_UniqueUpdateID;
		Notification.m_bCoordinateWait = true;

		if (!bOtherUpdateRunning)
			co_await fp_CoordinateUpdateStage(_pState, Notification);

		// Send the self-update result with its own update ID even when another operation owns the displayed stage.
		Notification.m_bCoordinateWait = false;
		co_await mp_pUpdateNotifier->f_Send(Notification);
		bOtherUpdateRunning = _pState->m_bPendingSelfUpdate && fp_IsOtherUpdateRunning(*_pState);

		if (fp_IsRemovedSelfUpdateSource(*_pState))
			co_return {};

		if (_pState->m_bPendingSelfUpdate && _pState->m_bSuperseded && fp_RecordSupersededSelfUpdateFinished(*_pState, _Stage, Installed))
		{
			co_await fp_UpdateApplicationJson(_pState->m_pApplication);
			co_return {};
		}

		if
		(
			_Stage == EUpdateStage::EUpdateStage_Finished
			&&
			(
				Application.m_LastInstalledVersion != Installed.m_Version
				|| Application.m_LastInstalledVersionInfo != Installed.m_Info
				|| (_pState->m_bPendingSelfUpdate && _pState->m_bSuperseded)
			)
		)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Not recording version {} of application '{}' as finished, since another update replaced it"
					, Installed.m_Version
					, Application.m_Name
				)
			;

			co_return {};
		}

		if (_Stage == EUpdateStage::EUpdateStage_Failed && _pState->m_bPendingSelfUpdate)
		{
			if (fp_IsOtherAttemptRecorded(*_pState))
				co_return {};

			// Copy the installed metadata when the legacy record lacks a build. Recording the attempt only supplies the ID, timestamp and
			// retry sequence.
			if
			(
				!_pState->m_bSetLastTried
				&& _pState->m_VersionID.f_IsValid()
				&& (bOtherUpdateRunning || _Stage != Application.m_UpdateStage)
				&& Application.m_LastInstalledVersion == _pState->m_VersionID
				&& Application.m_LastInstalledVersionInfo.m_Time == _pState->m_VersionTime
				&& Application.m_LastInstalledVersionInfo.m_RetrySequence == _pState->m_VersionRetrySequence
			)
			{
				Application.m_LastTriedInstalledVersionInfo = Application.m_LastInstalledVersionInfo;
			}
		}

		bool bUpdatedAppInfo = false;

		if (bOtherUpdateRunning || _Stage != Application.m_UpdateStage)
		{
			if (_Stage == EUpdateStage::EUpdateStage_Finished)
			{
				Application.m_LastInstalledVersionFinished = Application.m_LastInstalledVersion;
				Application.m_LastInstalledVersionInfoFinished = Application.m_LastInstalledVersionInfo;
				Application.m_LastMigratedVersion = Application.m_LastInstalledVersion;
				Application.m_LastMigratedVersionInfo = Application.m_LastInstalledVersionInfo;
				bUpdatedAppInfo = true;

				fp_SendAppChange_AddedOrChanged(*_pState->m_pApplication);
			}
			else if (_Stage == EUpdateStage::EUpdateStage_Failed)
			{
				bUpdatedAppInfo = true;

				// Publish the failure notification before exposing the failure in the application list.
				_pState->m_bFailureRecorded = true;
				fp_RecordFailedUpdate(_pState, _Message);
				fp_SendAppChange_AddedOrChanged(*_pState->m_pApplication);
			}

			// Preserve the stage owned by the other update. Peers receive its next stage together with the recorded result.
			if (!bOtherUpdateRunning)
			{
				Application.m_UpdateStage = _Stage;
				fp_OnAppUpdateInfoChange(_pState->m_pApplication);
			}
		}

		if (bUpdatedAppInfo)
			co_await fp_UpdateApplicationJson(_pState->m_pApplication);

		co_return {};
	}

	bool CAppManagerActor::fp_IsOtherUpdateRunning(CUpdateApplicationState const &_State)
	{
		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			auto pUpdate = pUpdateWeak.f_Lock();
			if (pUpdate && pUpdate.f_Get() != &_State && pUpdate->m_pApplication.f_Get() == _State.m_pApplication.f_Get())
				return true;
		}

		return false;
	}

	bool CAppManagerActor::fp_IsRemovedSelfUpdateSource(CUpdateApplicationState const &_State)
	{
		auto &Application = *_State.m_pApplication;

		if (!_State.m_bPendingSelfUpdate || !Application.m_bDeleted)
			return false;

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Not recording the result of self-update version {} of application '{}', since the application was removed"
				, _State.m_VersionID
				, Application.m_Name
			)
		;

		return true;
	}

	// For a superseded self-update, preserve the newer attempt's stage and failure information. Record completion only if the installed
	// snapshot matches the reported build and the installed ID and metadata still match that snapshot.
	bool CAppManagerActor::fp_RecordSupersededSelfUpdateFinished(CUpdateApplicationState const &_State, EUpdateStage _Stage, CInstalledVersion const &_Installed)
	{
		auto &Application = *_State.m_pApplication;

		if
		(
			_Stage != EUpdateStage::EUpdateStage_Finished
			|| _Installed.m_Version != _State.m_VersionID
			|| _Installed.m_Info.m_Time != _State.m_VersionTime
			|| Application.m_LastInstalledVersion != _Installed.m_Version
			|| Application.m_LastInstalledVersionInfo != _Installed.m_Info
		)
		{
			return false;
		}

		Application.m_LastInstalledVersionFinished = _Installed.m_Version;
		Application.m_LastInstalledVersionInfoFinished = _Installed.m_Info;
		Application.m_LastMigratedVersion = _Installed.m_Version;
		Application.m_LastMigratedVersionInfo = _Installed.m_Info;

		fp_SendAppChange_AddedOrChanged(*_State.m_pApplication);
		fp_OnAppUpdateInfoChange(_State.m_pApplication);
		return true;
	}

	// A later attempt owns its own result. If a legacy self-update record lacks a build, only an attempt recorded in this process can
	// supersede it.
	bool CAppManagerActor::fp_IsOtherAttemptRecorded(CUpdateApplicationState const &_State)
	{
		auto &Application = *_State.m_pApplication;

		bool bOtherAttempt
			= _State.m_bSuperseded
			||
			(
				_State.m_bSetLastTried
				&&
				(
					Application.m_LastTriedInstalledVersion != _State.m_VersionID
					|| Application.m_LastTriedInstalledVersionInfo.m_Time != _State.m_VersionTime
					|| Application.m_LastTriedInstalledVersionInfo.m_RetrySequence != _State.m_VersionRetrySequence
				)
			)
		;

		if (bOtherAttempt)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Not recording the failure of self-update version {} of application '{}', since another update recorded its attempt"
					, _State.m_VersionID
					, Application.m_Name
				)
			;

			return true;
		}

		return false;
	}

	TCFuture<void> CAppManagerActor::fp_CoordinateUpdateStage(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, CAppManagerInterface::CUpdateNotification _Notification)
	{
		EUpdateStage Stage = _Notification.m_Stage;
		auto &Application = *_pState->m_pApplication;

		if (Stage != Application.m_WantUpdateStage)
		{
			Application.m_WantUpdateStage = Stage;
			if (Stage == EUpdateStage::EUpdateStage_SyncStart)
				Application.m_UpdateStartSequence = ++mp_AppStageChangeSequence;
			fp_OnAppUpdateInfoChange(_pState->m_pApplication);
		}

		if (Stage == EUpdateStage::EUpdateStage_SyncStart)
		{
			co_await mp_pUpdateNotifier->f_Send(_Notification);
			co_await fp_Coordination_WaitForOurAppsTurnToUpdate(_pState);
		}

		auto UpdateType = Application.f_GetUpdateType(_pState->m_bBypassCoordination);
		switch (UpdateType)
		{
		case EDistributedAppUpdateType_AllAtOnce:
		case EDistributedAppUpdateType_OneAtATime:
			{
				if (Stage == EUpdateStage::EUpdateStage_None)
				{
					co_await mp_pUpdateNotifier->f_Send(_Notification);
					co_await fp_Coordination_WaitForAllToReachWantUpdateStage
						(
							_pState
							, EUpdateStage::EUpdateStage_None
							, 10.0 * 60.0
							, EWaitStageFlag_IgnoreFailed | EWaitStageFlag_DisallowInProgressStates
							, TCFunctionMutable<bool ()>{}
						)
					;
				}
				else if (Stage == EUpdateStage::EUpdateStage_StopOldApp)
				{
					co_await mp_pUpdateNotifier->f_Send(_Notification);
					if (UpdateType == EDistributedAppUpdateType_OneAtATime)
						co_await fp_Coordination_OneAtATime_WaitForOurTurnToUpdate(_pState);
					else
					{
						co_await fp_Coordination_WaitForAllToReachWantUpdateStage
							(
								_pState
								, EUpdateStage::EUpdateStage_StopOldApp
								, 30.0 * 60.0
								, EWaitStageFlag_None
								, TCFunctionMutable<bool ()>{}
							)
						;
					}
				}
				break;
			}
		case EDistributedAppUpdateType_Independent:
			{
				break;
			}
		default:
			{
				DNeverGetHere;
				break;
			}
		}

		co_return {};
	}

	// Keep the earlier result and retry hold if the attempt has no valid version ID. A download can fail after selecting an ID but
	// before reading package metadata.
	void CAppManagerActor::fp_RecordFailedUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> const &_pState, CStr const &_Message)
	{
		if (!_pState->m_VersionID.f_IsValid())
			return;

		// A cancelled update isn't tried again, also when it was deferred before
		if (_pState->m_bCancel)
			_pState->m_bRefusedBeforeStop = false;

		auto &Application = *_pState->m_pApplication;

		CFailedUpdateAttempt Attempt;
		Attempt.m_FailureStage = _pState->m_bPendingSelfUpdate ? EUpdateStage::EUpdateStage_StartNewApp : Application.m_UpdateStage;
		Attempt.m_VersionTime = _pState->m_VersionTime;
		Attempt.m_VersionRetrySequence = _pState->m_VersionRetrySequence;
		Attempt.m_Error = _Message;

		if (_pState->m_bRefusedBeforeStop)
			mp_bPendingAutoUpdate = true;
		if (_pState->m_bRefusedBeforeStop || Attempt.m_FailureStage <= EUpdateStage::EUpdateStage_DownloadVersion)
			fp_KeepFailureHold(*_pState, Attempt);

		if (Application.m_LastFailedInstalledVersionFailureStage != Attempt.m_FailureStage)
			Application.m_LastFailedInstalledVersionFailureStage = Attempt.m_FailureStage;
		if (Attempt.m_FailureStage > EUpdateStage::EUpdateStage_DownloadVersion)
		{
			Application.m_LastFailedInstalledVersion = _pState->m_VersionID;
			Application.m_LastFailedInstalledVersionTime = Attempt.m_VersionTime;
			Application.m_LastFailedInstalledVersionRetrySequence = Attempt.m_VersionRetrySequence;
		}
		if (!_pState->m_bSetLastTried)
		{
			Application.m_LastTriedInstalledVersion = _pState->m_VersionID;
			Application.m_LastTriedInstalledVersionInfo.m_Time = Attempt.m_VersionTime;
			Application.m_LastTriedInstalledVersionInfo.m_RetrySequence = Attempt.m_VersionRetrySequence;

			auto pPending = mp_pPendingSelfUpdate.f_Lock();
			if (pPending && pPending.f_Get() != _pState.f_Get() && pPending->m_pApplication.f_Get() == _pState->m_pApplication.f_Get())
				pPending->m_bSuperseded = true;
		}
		Application.m_LastTriedInstalledVersionError = Attempt.m_Error;

		// Pending updates of other applications repeat the checks after each operation without a pause, so those skip the version for a moment
		if (_pState->m_bAutomatic && !_pState->m_bRefusedBeforeStop && Attempt.m_FailureStage <= EUpdateStage::EUpdateStage_DownloadVersion)
		{
			Application.m_FailedDownload = fg_Tuple(_pState->m_VersionID, _pState->m_VersionTime, _pState->m_VersionRetrySequence);
			++Application.m_iFailedDownload;
		}
	}

	// Keep the retry hold for a matching version ID when the time is unknown, or when the time matches and the retry sequence has not advanced.
	// Without a matching hold, record a refusal before stop at the download stage so it can be retried.
	void CAppManagerActor::fp_KeepFailureHold(CUpdateApplicationState const &_State, CFailedUpdateAttempt &o_Attempt)
	{
		auto &Application = *_State.m_pApplication;

		bool bSameBuild
			= !o_Attempt.m_VersionTime.f_IsValid()
			|| (Application.m_LastFailedInstalledVersionTime == o_Attempt.m_VersionTime && Application.m_LastFailedInstalledVersionRetrySequence >= o_Attempt.m_VersionRetrySequence)
		;

		bool bKeepsFailureHold
			= Application.m_LastFailedInstalledVersionFailureStage > EUpdateStage::EUpdateStage_DownloadVersion
			&& Application.m_LastFailedInstalledVersion == _State.m_VersionID
			&& bSameBuild
		;

		if (bKeepsFailureHold)
		{
			o_Attempt.m_FailureStage = Application.m_LastFailedInstalledVersionFailureStage;
			o_Attempt.m_VersionTime = Application.m_LastFailedInstalledVersionTime;
			o_Attempt.m_VersionRetrySequence = Application.m_LastFailedInstalledVersionRetrySequence;

			// Application info keeps the error that holds automatic retries. The failure notification and result still describe the current
			// attempt.
			CStr FailureHoldError = _State.m_FailureHoldError;
			if
			(
				!_State.m_bSetLastTried
				&& Application.m_LastTriedInstalledVersion == Application.m_LastFailedInstalledVersion
				&& Application.m_LastTriedInstalledVersionInfo.m_Time == o_Attempt.m_VersionTime
				&& Application.m_LastTriedInstalledVersionInfo.m_RetrySequence == o_Attempt.m_VersionRetrySequence
			)
			{
				FailureHoldError = Application.m_LastTriedInstalledVersionError;
			}

			if (!FailureHoldError.f_IsEmpty())
				o_Attempt.m_Error = FailureHoldError;
		}
		else if (_State.m_bRefusedBeforeStop)
			o_Attempt.m_FailureStage = EUpdateStage::EUpdateStage_DownloadVersion;
	}
}
