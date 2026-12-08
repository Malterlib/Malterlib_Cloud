// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_Database.h"

#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	using namespace NAppManagerDatabase;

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

		CStr SubscriptionID = fg_RandomID(pThis->mp_UpdateNotificationSubscriptions);
		auto &Subscription = pThis->mp_UpdateNotificationSubscriptions[SubscriptionID];
		Subscription.m_fOnUpdate = fg_Move(_Params.m_fOnNotification);
		Subscription.m_bWaitForResult = _Params.m_bWaitForNotification;
		Subscription.m_CallingHostInfo = CallingHostInfo;

		Auditor.f_Info(fg_Format("Subscribe to update notifications '{}'", SubscriptionID));

		if (_Params.m_LastSeenUniqueSequence != TCLimitsInt<uint64>::mc_Max)
			pThis->fp_SendMissedUpdateNotifications(SubscriptionID, _Params.m_LastSeenUniqueSequence) > fg_LogError("UpdateNotifications", "Send missed update notification failed");

		co_return
			(
				g_ActorSubscription / [pThis, SubscriptionID, Auditor]() -> TCFuture<void>
				{
					Auditor.f_Info(fg_Format("Unsubscribe from update notifications '{}'", SubscriptionID));

					auto pUpdateNotificationSubscriptions = pThis->mp_UpdateNotificationSubscriptions.f_FindEqual(SubscriptionID);
					if (!pUpdateNotificationSubscriptions)
						co_return {};

					// A callback that is still running holds the turn of the sequencer until it returns, and it can be waiting for this
					// unsubscription, so the destruction of the sequencer isn't waited for. Neither is the destruction of the callback, which waits
					// for the cleanup of the callback, and that cleanup can wait for a callback in flight that waits for this unsubscription.
					fg_Move(pUpdateNotificationSubscriptions->m_Sequencer).f_Destroy() > fg_LogError("UpdateNotifications", "Failed to destroy subscription sequencer");
					fg_Move(pUpdateNotificationSubscriptions->m_fOnUpdate).f_Destroy() > fg_LogError("UpdateNotifications", "Failed to destroy subscription");
					auto Unsubscribed = fg_Move(pUpdateNotificationSubscriptions->m_Unsubscribed);

					pThis->mp_UpdateNotificationSubscriptions.f_Remove(SubscriptionID);

					// The delivery that waits for a running permission check or callback ends once it finds the subscription removed, which releases
					// the turn, the missed notifications and the update that waits for it, while the check or callback finishes on its own.
					if (Unsubscribed)
						Unsubscribed->f_SetResult();

					co_return {};
				}
			)
		;
	}

	TCFuture<void> CAppManagerActor::fp_SendMissedUpdateNotifications(CStr _SubscriptionID, uint64 _LastSeenNotification)
	{
		// A subscriber that unsubscribed no longer needs its missed notifications.
		CUpdateNotificationSubscription *pSubscription = nullptr;
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> TCAsyncResult<void>
				{
					TCAsyncResult<void> Result;
					pSubscription = mp_UpdateNotificationSubscriptions.f_FindEqual(_SubscriptionID);
					if (!pSubscription)
						Result.f_SetResult();
					return Result;
				}
			)
		;

		// The turn of a subscriber that unsubscribes fails with the destroyed sequencer, so the result is checked after the subscription is.
		auto SequenceSubscriptionResult = co_await pSubscription->m_Sequencer.f_Sequence().f_Wrap();
		if (!SequenceSubscriptionResult)
			co_return SequenceSubscriptionResult.f_GetException();
		auto SequenceSubscription = fg_Move(*SequenceSubscriptionResult);

		// The notifications from the first one queued for the subscriber on are sent to it in their own turns. A notification is stored before
		// it is queued, so the read snapshot is taken while none is being stored, and the ones queued for the subscriber are told by their
		// sequence numbers, since a history clear can remove some of them. The snapshot doesn't change, so it is read after the turn ends and
		// doesn't hold up the notifications that are stored meanwhile.
		TCVector<CAppManagerInterface::CUpdateNotification> NotificationsToSend;
		{
			CActorSubscription StoreSequenceSubscription = co_await mp_UpdateNotificationSequencer.f_Sequence();

			auto ReadTransaction = co_await mp_DatabaseActor(&CDatabaseActor::f_OpenTransactionRead);

			StoreSequenceSubscription.f_Clear();

			NotificationsToSend = co_await fg_Move(ReadTransaction).f_BlockingDispatch
				(
					[_LastSeenNotification](CDatabaseActor::CTransactionRead &&_ReadTransaction)
					{
						auto iNotification = _ReadTransaction.m_Transaction.f_ReadCursor(CUpdateNotificationKey::mc_Prefix);
						iNotification.f_FindLowerBound(CUpdateNotificationKey::mc_Prefix, _LastSeenNotification);

						TCVector<CAppManagerInterface::CUpdateNotification> Return;
						for (; iNotification; ++iNotification)
						{
							auto Key = iNotification.f_Key<CUpdateNotificationKey>();
							if (Key.m_UniqueSequence <= _LastSeenNotification)
								continue;

							Return.f_Insert(fg_Move(iNotification.f_Value<CUpdateNotificationValue>().m_Notification));
						}

						return Return;
					}
					, "Error reading notification data from database"
				)
			;
		}

		for (auto &Notification : NotificationsToSend)
		{
			if (Notification.m_UniqueSequence >= pSubscription->m_FirstQueuedUniqueSequence)
				break;

			co_await fp_SendUpdateNotification(_SubscriptionID, Notification, false);
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_SendUpdateNotification(CStr _SubscriptionID, CAppManagerInterface::CUpdateNotification _Notification, bool _bSequence)
	{
		// The permission checks and callbacks of a subscriber can finish in another order than they started, and the notifications of a
		// subscriber that doesn't wait for them are sent before the earlier ones were handled, so each subscriber handles one notification at a
		// time, in the order they were queued for it. The turn is held until the callback returns, also after the update that sent the
		// notification stopped waiting for it, so that a slow callback can't finish after a later one. A subscriber that unsubscribed, also from
		// the callback, no longer needs the notification, so it doesn't count as failing to handle it.
		CUpdateNotificationSubscription *pSubscription = nullptr;

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> TCAsyncResult<void>
				{
					TCAsyncResult<void> Result;
					pSubscription = mp_UpdateNotificationSubscriptions.f_FindEqual(_SubscriptionID);
					if (!pSubscription)
						Result.f_SetResult();
					return Result;
				}
			)
		;

		// Unsubscribing destroys the sequencer and the callback, which fails the turns and calls still waiting, so each result is checked after the
		// subscription is.
		CActorSubscription SequenceSubscription;
		if (_bSequence)
		{
			auto SequenceSubscriptionResult = co_await pSubscription->m_Sequencer.f_Sequence().f_Wrap();
			if (!SequenceSubscriptionResult)
				co_return SequenceSubscriptionResult.f_GetException();
			SequenceSubscription = fg_Move(*SequenceSubscriptionResult);
		}

		CStr AppPermission = fg_Format("AppManager/App/{}", _Notification.m_Application);

		// A subscriber has one permission check or callback running at a time, since the replay of its missed notifications holds its turn too.
		// Unsubscribing ends the wait for either of them, also for a permission check that waits for an authentication.
		TCPromiseFuturePair<void> CheckUnsubscribed;
		pSubscription->m_Unsubscribed = fg_Move(CheckUnsubscribed.m_Promise);

		auto HasPermissionFuture = mp_Permissions.f_HasPermission("AppManager Update Event", {"AppManager/AppAll", AppPermission}, pSubscription->m_CallingHostInfo).f_Timeout
			(
				60.0
				, "Timed out waiting for permission in OnUpdate callback to {}"_f << pSubscription->m_CallingHostInfo.f_GetRealHostID()
			)
		;
		auto HasPermissionResult = co_await fg_AnyDone(fg_Move(HasPermissionFuture), fg_Move(CheckUnsubscribed.m_Future)).f_Wrap();
		pSubscription->m_Unsubscribed.f_Clear();
		if (!HasPermissionResult)
			co_return HasPermissionResult.f_GetException();

		auto &HasPermission = fg_Get<0>(*HasPermissionResult);
		if (HasPermission && *HasPermission)
		{
			TCPromiseFuturePair<void> CallbackUnsubscribed;
			pSubscription->m_Unsubscribed = fg_Move(CallbackUnsubscribed.m_Promise);

			auto CallbackResult = co_await fg_AnyDone(pSubscription->m_fOnUpdate(fg_Move(_Notification)), fg_Move(CallbackUnsubscribed.m_Future)).f_Wrap();
			pSubscription->m_Unsubscribed.f_Clear();
			if (!CallbackResult)
				co_return CallbackResult.f_GetException();
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_SendUpdateNotifications(CAppManagerInterface::CUpdateNotification _Notification)
	{
		TCFutureVector<void> OnUpdateResultsVector;

		{
			// Storing a notification that cleans up the database first can finish after a later notification was stored. A subscriber that
			// resumes after the last notification it got, as CloudManager does, would then miss the earlier one, so the notifications are queued
			// for the subscribers in the order of their sequence numbers. fp_SendUpdateNotification queues a notification before it suspends.
			auto StoreSequenceSubscription = co_await mp_UpdateNotificationSequencer.f_Sequence();

			_Notification.m_UniqueSequence = co_await fp_StoreUpdateNotification(_Notification);

			for (auto &Subscription : mp_UpdateNotificationSubscriptions)
			{
				if (Subscription.m_FirstQueuedUniqueSequence == TCLimitsInt<uint64>::mc_Max)
					Subscription.m_FirstQueuedUniqueSequence = _Notification.m_UniqueSequence;

				auto Future = fp_SendUpdateNotification(mp_UpdateNotificationSubscriptions.fs_GetKey(Subscription), _Notification, true);

				// The callbacks of the subscriber can be slow to return, so the update waits at most mp_UpdateNotificationTimeout for its notification to be handled.
				// The notification is still sent in its turn after that. Updates don't wait once shutdown started, which waits for them to end. The
				// permission check runs in the turn too, so a callback of a subscriber that is still running also holds up the updates of applications
				// that the subscriber has no access to, at most for that time: subscribers that wait for their notifications return from them promptly.
				// A subscriber whose callback never returns while its connection stays open keeps a queued delivery per notification, which is one per
				// update stage: subscribers are trusted AppManager peers and tools that return from their callbacks, and a lost connection ends the
				// subscription with its queue.
				if (Subscription.m_bWaitForResult && !mp_bUpdateNotificationWaitsReleased)
				{
					fg_Move(Future).f_Timeout(mp_UpdateNotificationTimeout, "Timed out waiting for OnUpdate callback to {}"_f << Subscription.m_CallingHostInfo.f_GetRealHostID())
						> OnUpdateResultsVector
					;
				}
				else
					fg_Move(Future) > fg_LogWarning("UpdateNotifications", "Send non-waiting update notification failed");
			}
		}

		if (OnUpdateResultsVector.f_IsEmpty())
			co_return {};

		// Shutdown ends the wait, while the notifications are still sent in their turns.
		TCPromiseFuturePair<void> Released;
		uint64 iRelease = ++mp_iUpdateNotificationWaitRelease;
		mp_UpdateNotificationWaitReleases[iRelease] = fg_Move(Released.m_Promise);

		auto Result = co_await fg_AnyDone(fg_AllDone(OnUpdateResultsVector), fg_Move(Released.m_Future)).f_Wrap();

		if (auto *pRelease = mp_UpdateNotificationWaitReleases.f_FindEqual(iRelease))
		{
			pRelease->f_SetResult();
			mp_UpdateNotificationWaitReleases.f_Remove(iRelease);
		}

		if (!Result)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to send update notification: {}", Result.f_GetExceptionStr());

		co_return {};
	}

	void CAppManagerActor::fp_ReleaseUpdateNotificationWaits()
	{
		mp_bUpdateNotificationWaitsReleased = true;

		auto Releases = fg_Move(mp_UpdateNotificationWaitReleases);
		for (auto &Release : Releases)
			Release.f_SetResult();
	}

	TCFuture<void> CAppManagerActor::fp_OnUpdateEvent(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, EUpdateStage _Stage, NStr::CStr _Message)
	{
		auto &Application = *_pState->m_pApplication;

		// Snapshot the installed version before notifying subscribers. A manual update can replace it while notification is suspended, in which
		// case this completion must leave the replacement's state alone.
		auto InstalledVersion = Application.m_LastInstalledVersion;
		auto InstalledVersionInfo = Application.m_LastInstalledVersionInfo;

		auto fOtherUpdateRunning = [&]
			{
				for (auto &pUpdateWeak : mp_RunningUpdates)
				{
					auto pUpdate = pUpdateWeak.f_Lock();
					if (pUpdate && pUpdate.f_Get() != _pState.f_Get() && pUpdate->m_pApplication.f_Get() == _pState->m_pApplication.f_Get())
						return true;
				}

				return false;
			}
		;

		// An update that recorded its attempt while startup finishes a self-update records its own result. The self-update still finished while
		// its build is installed, so record that without touching the stage of the other attempt. Returns false for other stages and when the
		// installed files changed. A reinstall of the same build counts as the same files, and a failure of that reinstall still prevents launches.
		auto fRecordSupersededSelfUpdateFinished = [&]() -> bool
			{
				if
				(
					_Stage != EUpdateStage::EUpdateStage_Finished
					|| InstalledVersion != _pState->m_VersionID
					|| InstalledVersionInfo.m_Time != _pState->m_VersionTime
					|| Application.m_LastInstalledVersion != InstalledVersion
					|| Application.m_LastInstalledVersionInfo != InstalledVersionInfo
				)
				{
					return false;
				}

				Application.m_LastInstalledVersionFinished = InstalledVersion;
				Application.m_LastInstalledVersionInfoFinished = InstalledVersionInfo;
				Application.m_LastMigratedVersion = InstalledVersion;
				Application.m_LastMigratedVersionInfo = InstalledVersionInfo;

				// The coordinating AppManagers get the finished version too, while the update stages stay those of the other attempt.
				fp_SendAppChange_AddedOrChanged(*_pState->m_pApplication);
				fp_OnAppUpdateInfoChange(_pState->m_pApplication);
				return true;
			}
		;

		// The removal of an application during startup ends what this process knows of it, also of the self-update that startup finishes.
		auto fApplicationRemoved = [&]
			{
				if (!_pState->m_bPendingSelfUpdate || !Application.m_bDeleted)
					return false;

				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Info
						, "Not recording the result of self-update version {} of application '{}', since the application was removed"
						, _pState->m_VersionID
						, Application.m_Name
					)
				;

				return true;
			}
		;

		if (fApplicationRemoved())
			co_return {};

		// The other attempt sent notifications with its own update ID before it recorded its attempt. CloudManager keeps the update state of the
		// last update ID of an application, so a notification of the superseded self-update here would replace the state of the other attempt.
		// An attempt that starts during startup and hasn't recorded its attempt yet when the self-update's result arrives only shows in
		// CloudManager behind that result: updates of the self-update source during its startup aren't a normal path.
		if (_pState->m_bPendingSelfUpdate && _pState->m_bSuperseded)
		{
			if (fRecordSupersededSelfUpdateFinished())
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

		// Another update can replace the files of a pending self-update while startup is still delayed.
		if
		(
			_Stage == EUpdateStage::EUpdateStage_Finished
			&& _pState->m_bPendingSelfUpdate
			&& (InstalledVersion != _pState->m_VersionID || InstalledVersionInfo.m_Time != _pState->m_VersionTime)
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

		// Another update that runs without having recorded an attempt, such as a dry run, owns the update stages of the application. It can end
		// without a result, and startup already removed the pending record, so the result of the self-update is still recorded.
		bool bOtherUpdateRunning = _pState->m_bPendingSelfUpdate && fOtherUpdateRunning();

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
		{
			auto &Application = *_pState->m_pApplication;

			if (_Stage != Application.m_WantUpdateStage)
			{
				Application.m_WantUpdateStage = _Stage;
				if (_Stage == EUpdateStage::EUpdateStage_SyncStart)
					Application.m_UpdateStartSequence = ++mp_AppStageChangeSequence;
				fp_OnAppUpdateInfoChange(_pState->m_pApplication);
			}

			if (_Stage == EUpdateStage::EUpdateStage_SyncStart)
			{
				co_await fp_SendUpdateNotifications(Notification);
				co_await fp_Coordination_WaitForOurAppsTurnToUpdate(_pState);
			}

			auto UpdateType = Application.f_GetUpdateType(_pState->m_bBypassCoordination);
			switch (UpdateType)
			{
			case EDistributedAppUpdateType_AllAtOnce:
			case EDistributedAppUpdateType_OneAtATime:
				{
					if (_Stage == EUpdateStage::EUpdateStage_None)
					{
						co_await fp_SendUpdateNotifications(Notification);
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
					else if (_Stage == EUpdateStage::EUpdateStage_StopOldApp)
					{
						co_await fp_SendUpdateNotifications(Notification);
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
		}

		bool bUpdatedAppInfo = false;

		// The notification carries the update ID of this attempt, so subscribers get it also while another update owns the update stages. Storing
		// the notification fails only with a broken state database, and then the result isn't recorded, as on master.
		Notification.m_bCoordinateWait = false;
		co_await fp_SendUpdateNotifications(Notification);
		bOtherUpdateRunning = _pState->m_bPendingSelfUpdate && fOtherUpdateRunning();

		if (fApplicationRemoved())
			co_return {};

		// An update can also record its attempt while the subscribers are notified.
		if (_pState->m_bPendingSelfUpdate && _pState->m_bSuperseded && fRecordSupersededSelfUpdateFinished())
		{
			co_await fp_UpdateApplicationJson(_pState->m_pApplication);
			co_return {};
		}

		if
		(
			_Stage == EUpdateStage::EUpdateStage_Finished
			&&
			(
				Application.m_LastInstalledVersion != InstalledVersion
				|| Application.m_LastInstalledVersionInfo != InstalledVersionInfo
				|| (_pState->m_bPendingSelfUpdate && _pState->m_bSuperseded)
			)
		)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Not recording version {} of application '{}' as finished, since another update replaced it"
					, InstalledVersion
					, Application.m_Name
				)
			;

			co_return {};
		}

		// An update that recorded its attempt while startup finishes a self-update records its own attempt, stage and failure. When the earlier
		// AppManager didn't record the attempt of the self-update, the last tried version names an earlier attempt, so only an attempt of this
		// process supersedes it, and its failure records its attempt.
		if (_Stage == EUpdateStage::EUpdateStage_Failed && _pState->m_bPendingSelfUpdate)
		{
			bool bOtherAttempt
				= _pState->m_bSuperseded
				||
				(
					_pState->m_bSetLastTried
					&&
					(
						Application.m_LastTriedInstalledVersion != _pState->m_VersionID
						|| Application.m_LastTriedInstalledVersionInfo.m_Time != _pState->m_VersionTime
						|| Application.m_LastTriedInstalledVersionInfo.m_RetrySequence != _pState->m_VersionRetrySequence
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
						, _pState->m_VersionID
						, Application.m_Name
					)
				;

				co_return {};
			}

			// A self-update that the earlier AppManager recorded without its build names the installed build. Recording its attempt below sets
			// only the ID, time and retry sequence, so the rest of the version info, like the tags, has to come from the installed build.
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
				// Subscribers get the error in the Failed notification. Application info shows the failure from here on, after they returned.
				_pState->m_bFailureRecorded = true;

				// A self-update that startup finishes failed launching the new version, but m_UpdateStage starts at None in this process. As on
				// master, the startup of every application decides the result, since the new build can be what makes a launch fail.
				//
				// An update from a package that fails before it reads the version of the package hasn't tried a version, so the result of the
				// last attempt stays, also a failure that holds automatic updates of that version.
				if (_pState->m_VersionID.f_IsValid())
				{
					EUpdateStage FailureStage = _pState->m_bPendingSelfUpdate ? EUpdateStage::EUpdateStage_StartNewApp : Application.m_UpdateStage;
					CTime VersionTime = _pState->m_VersionTime;
					uint32 VersionRetrySequence = _pState->m_VersionRetrySequence;
					CStr Error = _Message;

					// An environment that refused the update before the old application stopped deferred it, which counts as a failure before the
					// download, so automatic updates don't hold the version. A failure of the same build that holds automatic updates stays, as a
					// deferred manual retry of it didn't reach the step that failed. The retry is scheduled with the record, before the in-progress
					// scope of the update ends with a dependency pass, since a pass before the record finds the version failed and drops the retry.
					//
					// A retry of a version named by ID that is deferred before the download has no build time or retry sequence yet. It retries the
					// failed build of that ID, so it records the attempt with the build of the failure, which keeps the hold.
					if (_pState->m_bRefusedBeforeStop)
					{
						mp_bPendingAutoUpdate = true;

						bool bSameBuild
							= !VersionTime.f_IsValid()
							|| (Application.m_LastFailedInstalledVersionTime == VersionTime && Application.m_LastFailedInstalledVersionRetrySequence == VersionRetrySequence)
						;

						bool bKeepsFailureHold
							= Application.m_LastFailedInstalledVersionFailureStage > EUpdateStage::EUpdateStage_DownloadVersion
							&& Application.m_LastFailedInstalledVersion == _pState->m_VersionID
							&& bSameBuild
						;

						if (bKeepsFailureHold)
						{
							FailureStage = Application.m_LastFailedInstalledVersionFailureStage;
							VersionTime = Application.m_LastFailedInstalledVersionTime;
							VersionRetrySequence = Application.m_LastFailedInstalledVersionRetrySequence;

							// Application info keeps the error of the failure that holds automatic updates. The Failed notification and the result of the
							// retry report the deferral.
							CStr FailureHoldError = _pState->m_FailureHoldError;
							if
							(
								!_pState->m_bSetLastTried
								&& Application.m_LastTriedInstalledVersion == Application.m_LastFailedInstalledVersion
								&& Application.m_LastTriedInstalledVersionInfo.m_Time == VersionTime
								&& Application.m_LastTriedInstalledVersionInfo.m_RetrySequence == VersionRetrySequence
							)
							{
								FailureHoldError = Application.m_LastTriedInstalledVersionError;
							}

							if (!FailureHoldError.f_IsEmpty())
								Error = FailureHoldError;
						}
						else
							FailureStage = EUpdateStage::EUpdateStage_DownloadVersion;
					}

					if (Application.m_LastFailedInstalledVersionFailureStage != FailureStage)
						Application.m_LastFailedInstalledVersionFailureStage = FailureStage;
					if (FailureStage > EUpdateStage::EUpdateStage_DownloadVersion)
					{
						Application.m_LastFailedInstalledVersion = _pState->m_VersionID;
						Application.m_LastFailedInstalledVersionTime = VersionTime;
						Application.m_LastFailedInstalledVersionRetrySequence = VersionRetrySequence;
					}
					if (!_pState->m_bSetLastTried)
					{
						Application.m_LastTriedInstalledVersion = _pState->m_VersionID;
						Application.m_LastTriedInstalledVersionInfo.m_Time = VersionTime;
						Application.m_LastTriedInstalledVersionInfo.m_RetrySequence = VersionRetrySequence;

						// As when an update records its attempt before it fails, the result of a self-update that startup finishes must not replace
						// the result of this attempt.
						auto pPending = mp_pPendingSelfUpdate.f_Lock();
						if (pPending && pPending.f_Get() != _pState.f_Get() && pPending->m_pApplication.f_Get() == _pState->m_pApplication.f_Get())
							pPending->m_bSuperseded = true;
					}
					Application.m_LastTriedInstalledVersionError = Error;
				}

				fp_SendAppChange_AddedOrChanged(*_pState->m_pApplication);
			}

			// A self-update that startup finishes while another update of the application runs, like a dry run, leaves the stage to that update
			// and tells coordinating AppManagers its result with that update's next stage. Coordinated updates aren't used in production, and a
			// dry run during the startup of a self-update isn't a normal path.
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
}
